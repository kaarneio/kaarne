// SPDX-License-Identifier: AGPL-3.0-or-later
// The question card ("agents pose, humans rule"), shared by plan detail and
// the Questions board (workQuestions.js). A question with no plan (goal scoping,
// team-wide conventions) has no plan-detail page to live on, so the card is not
// tied to one: every question, owned or loose, gets the same ruling surface.
//
// proposed answers: a middle step between posing and ruling. Any
// signed-in Contributor can propose (the Propose action below is NOT
// admin-gated, unlike Answer/Withdraw); an admin can accept one verbatim
// ("Accept as ruling") or ignore all of them and write their own. This is
// the minimal read+author surface for that — a plain list plus a form,
// not a polished multi-select UI.
//
// Propose and answer share ONE input with two buttons (questionEditControls
// below) — see that function's own header for why.
//
// A second look for the single-plan page (and for the
// Questions board, which builds on it), at the end of this file: questionsSection() draws every question as ONE line that opens
// in place — an OPEN one (questionOpenRow: question, recommended option or proposal count, asked when; it opens to the
// question in full, body, options with the recommended one tagged, proposals with "accept as the ruling", the ruling line)
// and a RULED or WITHDRAWN one (questionRuledRow: question, chosen option or ruling, who and when; it opens to the full
// text, all options, the ruling and the decision memory it produced).
// Every action is the one above: the new look hands its own `look` to questionEditControls, so answer / propose / accept / withdraw / revise
// stay ONE copy of the logic. The three older row exports (openQuestionNode, answeredQuestionNode, withdrawnQuestionNode)
// and the DOM they build are unchanged — workQuestions.js and sessionGraph.js draw with them. (The titled
// card questionsCard() that held them is gone.)

import { api, friendlyMessage } from '../api.js';
import { notify } from '../ui/notices.js'; // UX-NOTICES
import { el, replace, notice, priorityChip, fmtDateTime, PRIORITY_LABELS } from '../dom.js';
import { linkifyText, viewerFileLink } from '../render/autolink.js'; // An absolute path / http(s) URL in plain text is a link
import { renderMarkdown } from '../render/markdown.js';
import { askAIBadge } from '../ui/chips.js';
import { linkChip } from './workShared.js';
import { askAI } from './quickChat.js';
import { questionPrompt } from './askAiTemplates.js';
import { whenIn } from '../localTime.js';
import { questionCode } from './workDerive.js'; // "Q4" out of a question's title
import { createImageAttachments, MAX_IMAGES } from './imageAttachments.js'; // attach / paste / drop on the ruling box
import { attachmentNode, droppedNote, formatBytes } from './attachmentsView.js'; // the strip and its click

// "Ask AI" on a question card: opens a chat
// pre-filled with an @-mention of THIS question, spawned with
// originKind/originId pointing back at it so the new session's own
// provenance shows what it was asked about — see quickChat.js's own
// header for the full design and its v1 scope note. Built on the
// kit's askAIBadge().
function askAIButton(qq) {
  return askAIBadge((errorSlot) => askAI(
    {
      workspace: qq.workspace_id, // the API's own naming quirk: this field holds the SLUG, not a numeric id
      kind: 'work',
      id: qq.question_id,
      title: qq.title,
      originKind: 'question',
      originId: qq.question_id,
    },
    errorSlot,
    { prompt: questionPrompt({
      id: qq.question_id, title: qq.title, workspace: qq.workspace_id, status: qq.status, priority: qq.priority, options: qq.options,
    }) }), { title: 'Open a chat pre-filled with this question' });
}

function questionHead(qq, glyph) {
  return el('div', { class: 'question-head' },
    el('span', { class: 'question-mark', 'aria-hidden': 'true' }, glyph),
    el('span', { class: 'question-title' }, qq.title),
    priorityChip(qq.priority));
}

function optionTags(opt, isChosen) {
  return [
    isChosen ? el('span', { class: 'chosen-tag' }, 'chosen') : null,
    opt.recommended ? el('span', { class: 'rec-tag' }, 'recommended') : null,
  ];
}

// The proposals read surface, shared by open and answered nodes.
// `onAccept(proposalId)`, when given (the open-question admin path only),
// draws an "Accept as ruling" button per proposal; omitted everywhere else
// (non-admins, and answered questions where the door has already closed).
function proposalsList(qq, onAccept) {
  const proposals = qq.proposals ?? [];
  if (!proposals.length) return null;
  return el('div', { class: 'question-proposals' },
    el('div', { class: 'question-proposals-heading muted' }, `${proposals.length} proposal(s)`),
    el('ul', { class: 'question-proposal-list' },
      proposals.map((p) => {
        const accepted = p.proposal_id === qq.accepted_proposal_id;
        return el('li', { class: 'question-proposal-row' + (accepted ? ' accepted' : '') },
          el('div', { class: 'question-proposal-body' }, renderMarkdown(p.body)),
          el('div', { class: 'question-proposal-caption muted', title: p.proposed_at ?? p.created_at ?? '' },
            `proposed by ${p.proposed_by ?? p.authorId ?? '—'} · ${fmtDateTime(p.proposed_at ?? p.created_at)}`,
            accepted ? el('span', { class: 'chosen-tag' }, 'accepted') : null),
          onAccept && !accepted
            ? el('button', {
                class: 'btn btn-small', type: 'button',
                onclick: () => onAccept(p.proposal_id),
              }, 'Accept as ruling')
            : null);
      })));
}

// ---- the images a question, its ruling and its proposals carry ------------------------------------------------------------------------------
// Rows carry `attachments` / `answer_attachments` / a proposal's `attachments` as [{ n, name, mediaType, bytes, url }] (GET /api/work/questions;
// absent or [] when none: the card then draws exactly what it drew before). Every picture is attachmentView.js's own node, so a click opens the
// viewer (ui/viewerLink.js) over THIS slot's images as the set (‹ n / N ›): no second opener. One image is a wide preview, two or more are equal
// tiles, a name and a size under each; `small` (the asker's pictures in an opened ruled question, a proposal's) draws the small tiles.
// Exported for the ask form, which draws the same strip. `opts.opener` is a test's stand-in for the viewer.
const imageRows = (rows) => (Array.isArray(rows) ? rows.filter((a) => a && typeof a === 'object') : []);
const imageCount = (rows) => imageRows(rows).length;
const imagesWord = (n) => `${n} image${n === 1 ? '' : 's'}`;

export function questionImagesNode(rows, label, { small = false, tight = false, opener } = {}) {
  const list = imageRows(rows);
  if (!list.length) return null;
  const size = small ? 'small' : list.length === 1 ? 'one' : 'many';
  const words = `${imagesWord(list.length)} ${label}`;
  return el('div', { class: `qi-imgs${tight ? ' qi-tight' : ''}`, role: 'group', 'aria-label': words },
    el('span', { class: 'ppr-k' }, words),
    el('div', { class: `qi-strip ${size}` }, list.map((a) => {
      const name = a.name || `image ${Number(a.n ?? 0) + 1}`;
      const bytes = formatBytes(a.bytes);
      return el('figure', { class: 'qi-img' },
        opener ? attachmentNode(a, list, opener) : attachmentNode(a, list),
        el('figcaption', {}, el('span', { class: 'ppr-tx', title: name }, name), bytes ? el('span', {}, bytes) : null));
    })));
}

// The mark on a question's one line: "3 + 1" = three pictures on the question, one on the ruling; "3" when only the
// question has them. null when there are none, so a line without pictures is the line it was.
export function imageMark(qq) {
  const asked = imageCount(qq.attachments);
  const ruled = imageCount(qq.answer_attachments);
  if (!asked && !ruled) return null;
  const words = [asked ? `${imagesWord(asked)} on the question` : null, ruled ? `${imagesWord(ruled)} on the ruling` : null].filter(Boolean).join(', ');
  return el('span', { class: 'qi-mark', title: words, role: 'img', 'aria-label': words },
    el('i', { 'aria-hidden': 'true' }), ruled ? `${asked} + ${ruled}` : String(asked));
}

// The "Revise ruling" form lists the ruling's CURRENT pictures, each with a ×: a click marks it to go with the next save (a second click takes
// the mark back); the save sends `remove_attachments` with those numbers. Nothing is removed until Save.
function currentImages(rows, removed) {
  const list = imageRows(rows);
  if (!list.length) return null;
  return el('div', { class: 'qi-imgs qi-current', role: 'group', 'aria-label': `Pictures on the current ruling: ${imagesWord(list.length)}` },
    el('span', { class: 'ppr-k' }, `${imagesWord(list.length)} on the current ruling · × takes one off when you save`),
    el('div', { class: 'qi-strip small' }, list.map((a) => {
      const name = a.name || `image ${Number(a.n ?? 0) + 1}`;
      const figure = el('figure', { class: 'qi-img' }, attachmentNode(a, list), el('figcaption', {}, el('span', { class: 'ppr-tx', title: name }, name)));
      const x = el('button', { class: 'qi-x', type: 'button', 'aria-pressed': 'false', 'aria-label': `Take ${name} off the ruling`, title: 'Take this image off the ruling when you save' }, '×');
      x.addEventListener('click', () => {
        const off = !removed.has(a.n);
        if (off) removed.add(a.n); else removed.delete(a.n);
        figure.classList.toggle('qi-removed', off);
        x.setAttribute('aria-pressed', String(off));
        x.setAttribute('aria-label', off ? `Keep ${name} on the ruling` : `Take ${name} off the ruling`);
      });
      figure.append(x);
      return figure;
    })));
}

// ONE input, two buttons: "propose" and "answer" share a single textarea.
// With two separate free-text boxes, whichever box you happened to
// type into decided whether the text became part of the ruling or
// evaporated (text typed into the propose box and then ruled by choosing an
// option was lost, since only the SEPARATE answer box was read). A
// single textarea feeds either action, so which button you click decides
// the outcome, not which box the cursor happened to be in when you typed.
//
// `onProposed(proposalRow)` splices a new proposal into the caller's row
// and redraws — the same echo-the-response-not-a-refetch discipline
// `patch()` below follows. Proposing is any-signed-in-user (not admin
// gated) and only accepted while the question is still 'open' (the server
// refuses otherwise) — so the Propose button only renders then. Answering
// stays admin-only.
//
// An answered or withdrawn question can still be corrected: a wrong ruling
// revised, or a withdrawal made on incomplete information reopened. The
// backend has no limit against it: answer_question
// (WorkStore.cpp) carries no status guard, and the PATCH route's own
// comment documents "supersession on re-answer" (the previous produced
// decision memory gets superseded by the new one automatically) — a
// changed ruling is just another `answer` call, by design
// (Schema.cpp's own comment on the question table: "a changed ruling is a
// re-answer, and ruling HISTORY lives in the superseded decision
// memories"). So this builds the
// interactive options+input+withdraw controls ONCE, shared by the
// always-visible open-question form and the admin-only "revise" toggle on
// answered/withdrawn rows below, instead of near-duplicate forms drifting
// apart.
//
// `look` is how the controls are DRAWN — the option row, the options box, the form, the button
// classes and the words on the buttons. LEGACY_LOOK is the DOM this function always built (the default, so every older
// caller is unchanged); PPR_LOOK (below, with the plan page's cards) is the plan page's. What a button DOES is the same in both.
const LEGACY_LOOK = {
  labels: { propose: 'Propose', answer: 'Answer', reAnswer: 'Save new ruling', withdraw: 'Withdraw' },
  placeholder: (isAdmin) => (isAdmin
    ? 'Write your notes here — Propose to save them for later, or Answer to rule now'
    : 'Propose an answer for the admin to consider'),
  small: 'btn btn-small',
  primary: 'btn btn-small btn-primary',
  withdrawForm: 'question-withdraw-form',
  option: (input, opt, isChosen) => el('label', { class: 'question-option' },
    input,
    el('span', { class: 'question-option-text' },
      el('span', { class: 'question-option-label' }, opt.label, optionTags(opt, isChosen)),
      opt.body ? el('span', { class: 'question-option-body' }, linkifyText(opt.body, { fileLink: viewerFileLink })) : null)),
  options: (nodes) => el('div', { class: 'question-options' }, nodes),
  form: ({ input, propose, answer, withdraw, withdrawSlot, msg }) => el('div', { class: 'question-answer-form inset' },
    input,
    el('div', { class: 'actions' }, propose, answer, withdraw),
    withdrawSlot,
    msg),
};

function questionEditControls(qq, isAdmin, applyRow, onProposed, look = LEGACY_LOOK) {
  const name = `qopt-${qq.question_id}-${qq.status}`;
  let chosen = qq.chosen_option ?? null;
  const options = (qq.options ?? []).map((opt, i) => {
    const input = el('input', { type: 'radio', class: look.radio ?? null, name, value: String(i), checked: i === chosen, disabled: !isAdmin });
    input.addEventListener('change', () => { chosen = i; });
    return look.option(input, opt, i === qq.chosen_option);
  });
  const optionsNode = options.length ? look.options(options) : null;

  // Proposing only makes sense while the question is still open (the
  // server refuses a proposal on an answered/withdrawn one). A non-admin
  // has nothing left to do here once it's closed — no ruling controls
  // either — so the whole form disappears for them.
  const canPropose = qq.status === 'open';
  if (!isAdmin && !canPropose) return { optionsNode, formNode: null };

  const msg = el('div', { class: look.slot ?? null });
  const withdrawSlot = el('div', { class: look.slot ?? null });
  const input = el('textarea', {
    rows: look.rows ?? '2',
    placeholder: look.placeholder(isAdmin),
    'aria-label': `Notes on ${qq.title}`,
  });
  // The ONE box takes pictures too — Attach image, paste, drop — and they go with whichever button is pressed (Rule
  // sends them as the ruling's, Propose as the proposal's). Only the new look has it (look.images); the older card is as it was.
  // `removed` = the numbers of the ruling's current pictures a revise takes off with its save.
  const images = look.images ? createImageAttachments({ message: msg }) : null;
  const removed = new Set();
  let attach = null;
  if (images) {
    images.attachBtn.className = look.small;
    images.attachBtn.textContent = 'Attach image';
    images.attachBtn.setAttribute('aria-label', `Attach images to the ruling or proposal on ${qq.title}`);
    images.attachBtn.title = `Attach images — up to ${MAX_IMAGES}, 5 MB each. Or paste one into the box, or drop it on the ruling line.`;
    images.strip.setAttribute('role', 'group');
    images.strip.setAttribute('aria-label', 'Images attached to what you send');
    input.addEventListener('paste', images.onPaste);
    images.fileInput.setAttribute('aria-hidden', 'true'); // the button is the control; the hidden input only opens the picker
    attach = el('div', { class: 'qi-attach' },
      isAdmin && qq.status === 'answered' ? currentImages(qq.answer_attachments, removed) : null,
      images.strip,
      images.fileInput);
  }

  // Prefill from the CURRENT ruling when revising an already-answered
  // question (a no-op for a genuinely open one — qq.answer is always
  // empty there). A withdrawn question's `answer` column holds the
  // WITHDRAWAL NOTE, not a ruling (see withdrawnQuestionNode below) —
  // prefilling that into a fresh ruling would be actively misleading, so
  // reopening one starts blank instead.
  if (isAdmin && qq.status === 'answered') input.value = qq.answer ?? '';

  async function patch(body) {
    try {
      // Both the mock and the real route echo the updated row — the
      // caller re-renders from that response, not a refetch.
      const echoed = await api.patch(`/api/work/questions/${encodeURIComponent(qq.question_id)}`, body);
      const { droppedAttachments, ...row } = echoed ?? {}; // The ruling's answer lists what the server refused
      applyRow(row);
      notify(body.status === 'withdrawn' ? 'Question withdrawn.' : body.answer != null ? 'Answer saved.' : 'Question saved.', { variant: 'success', id: 'question-save' }); // UX-NOTICES
      const lost = droppedNote({ droppedAttachments });
      if (lost) notify(lost, { variant: 'warning', id: 'question-dropped' }); // the card is redrawn from the row: a toast outlives it
    } catch (e) {
      replace(msg, notice('critical', friendlyMessage(e)));
    }
  }

  async function submitPropose() {
    const text = input.value.trim();
    if (!text) {
      replace(msg, notice('warning', 'A proposal needs some text.'));
      return;
    }
    try {
      const sent = images?.count() ? { body: text, attachments: images.images() } : { body: text };
      const created = await api.post(`/api/work/questions/${encodeURIComponent(qq.question_id)}/proposals`, sent);
      const { droppedAttachments, ...proposal } = created ?? {};
      input.value = '';
      images?.clear();
      const lost = droppedNote({ droppedAttachments });
      replace(msg, lost ? notice('warning', `Proposal added. ${lost}`) : notice('good', 'Proposal added.'));
      notify('Proposal added.', { variant: 'success' }); // UX-NOTICES
      if (lost) notify(lost, { variant: 'warning', id: 'question-dropped' });
      onProposed?.(proposal);
    } catch (e) {
      replace(msg, notice('critical', friendlyMessage(e)));
    }
  }

  function submitAnswer() {
    // Whatever sits in the shared box at the moment "Answer" is clicked
    // rides along with the ruling — text and a chosen option are
    // independent fields on the same PATCH body, so choosing an option
    // never silently drops text the way the two-box layout could.
    const text = input.value.trim();
    if (!text && chosen == null) {
      replace(msg, notice('warning', 'A ruling needs substance — pick an option and/or write an answer.'));
      return;
    }
    const body = { answer: text };
    if (chosen != null) body.chosen_option = chosen;
    if (images?.count()) body.attachments = images.images(); // The ruling's pictures
    if (removed.size) body.remove_attachments = [...removed].sort((a, b) => a - b);
    patch(body);
  }

  function showWithdrawForm() {
    const noteInput = el('input', { type: 'text', placeholder: 'Why withdraw? (required)', 'aria-label': 'Withdrawal note' });
    const form = el('form', { class: look.withdrawForm },
      noteInput,
      el('button', { class: look.small, type: 'submit' }, 'Confirm withdraw'),
      el('button', { class: look.small, type: 'button', onclick: () => replace(withdrawSlot) }, 'Cancel'));
    form.addEventListener('submit', (ev) => {
      ev.preventDefault();
      const note = noteInput.value.trim();
      if (!note) {
        replace(msg, notice('warning', 'Withdrawing a question requires a note.'));
        return;
      }
      patch({ status: 'withdrawn', note });
    });
    replace(withdrawSlot, form);
    noteInput.focus();
  }

  const propose = canPropose
    ? el('button', { class: look.small, type: 'button', onclick: submitPropose }, look.labels.propose)
    : null;
  const answer = isAdmin
    ? el('button', {
        class: look.primary, type: 'button', onclick: submitAnswer,
      }, qq.status === 'open' ? look.labels.answer : look.labels.reAnswer)
    : null;
  const withdraw = isAdmin
    ? el('button', { class: look.small, type: 'button', onclick: showWithdrawForm }, look.labels.withdraw)
    : null;

  const formNode = look.form({ input, propose, answer, withdraw, withdrawSlot, msg, attachBtn: images?.attachBtn ?? null, attach });
  // a file dragged anywhere over the form (the line, the strip, the button) is taken; the ruling line lights while it is over
  if (images) images.bindDrop(formNode, { mark: formNode.querySelector('.ppr-qanswer') });

  return { optionsNode, formNode };
}

// A raised_by session link ("who or what agent posted that"), when the question
// came from a session Kaarne itself spawned (nothing for a human-posed question, which
// carries no such link at all).
function raisedBySessionChip(qq) {
  const raisedBy = (qq.links ?? []).find((l) => l.relation === 'raised_by' && l.target_kind === 'session');
  return raisedBy ? el('div', { class: 'chip-row' }, linkChip(raisedBy)) : null;
}

export function openQuestionNode(qq, isAdmin, applyRow) {
  // accept one proposal as-is: no answer text, just the
  // pointer; the server fills the ruling in with the proposal's own body
  // verbatim. Proposals are open-question-only (propose_answer refuses
  // once a question leaves 'open'), so this stays here rather than moving
  // into the shared edit controls below.
  const acceptMsg = el('div', {});
  async function acceptProposal(proposalId) {
    try {
      applyRow(await api.patch(`/api/work/questions/${encodeURIComponent(qq.question_id)}`, { chosen_proposal_id: proposalId }));
      notify('Proposal accepted.', { variant: 'success' }); // UX-NOTICES
    } catch (e) {
      replace(acceptMsg, notice('critical', friendlyMessage(e)));
    }
  }

  const proposalsSlot = el('div', {}, proposalsList(qq, isAdmin ? acceptProposal : null));
  function onProposed(proposal) {
    const withProposal = { ...qq, proposals: [...(qq.proposals ?? []), proposal] };
    replace(proposalsSlot, proposalsList(withProposal, isAdmin ? acceptProposal : null));
    qq.proposals = withProposal.proposals; // keep this node's own copy in sync for subsequent redraws
  }

  const { optionsNode, formNode } = questionEditControls(qq, isAdmin, applyRow, onProposed);

  return el('li', { class: 'question-row' },
    questionHead(qq, '?'),
    raisedBySessionChip(qq),
    askAIButton(qq),
    qq.body ? el('div', { class: 'question-body' }, renderMarkdown(qq.body)) : null,
    optionsNode,
    acceptMsg,
    proposalsSlot,
    formNode ?? el('div', { class: 'question-caption muted' }, 'Awaiting a ruling — ruling is admin-gated (proposing above is not).'));
}

// isAdmin/applyRow (see questionEditControls' own header
// comment): drives the "Revise ruling…" toggle below — admin-only, absent
// entirely for anyone else, same gate the open-question form already used.
export function answeredQuestionNode(qq, isAdmin, applyRow) {
  const produced = (qq.links ?? []).find((l) => l.relation === 'produced' && l.target_kind === 'memory');
  const reviseSlot = el('div', {});
  let revising = false;
  function toggleRevise() {
    revising = !revising;
    reviseToggle.textContent = revising ? 'Cancel' : 'Revise ruling…';
    if (revising) {
      const { optionsNode, formNode } = questionEditControls(qq, isAdmin, applyRow);
      replace(reviseSlot, optionsNode, formNode);
    } else {
      replace(reviseSlot);
    }
  }
  const reviseToggle = isAdmin
    ? el('button', { class: 'btn btn-small', type: 'button', onclick: toggleRevise }, 'Revise ruling…')
    : null;

  return el('li', { class: 'question-row question-answered' },
    questionHead(qq, '✓'),
    raisedBySessionChip(qq),
    askAIButton(qq),
    qq.body ? el('div', { class: 'question-body' }, renderMarkdown(qq.body)) : null,
    (qq.options ?? []).length
      ? el('div', { class: 'question-options' },
          qq.options.map((opt, i) => el('div', { class: 'question-option readonly' + (i === qq.chosen_option ? ' chosen' : '') },
            el('span', { class: 'question-option-text' },
              el('span', { class: 'question-option-label' }, opt.label, optionTags(opt, i === qq.chosen_option)),
              opt.body ? el('span', { class: 'question-option-body' }, linkifyText(opt.body, { fileLink: viewerFileLink })) : null))))
      : null,
    qq.answer ? el('div', { class: 'question-ruling' }, renderMarkdown(qq.answer)) : null,
    el('div', { class: 'question-caption muted', title: qq.answered_at ?? '' },
      `ruled by ${qq.answered_by ?? '—'} · ${fmtDateTime(qq.answered_at)}`),
    proposalsList(qq, null),
    produced ? el('div', { class: 'chip-row' }, linkChip(produced)) : null,
    reviseToggle,
    reviseSlot);
}

export function withdrawnQuestionNode(qq, isAdmin, applyRow) {
  const reviseSlot = el('div', {});
  let revising = false;
  function toggleRevise() {
    revising = !revising;
    reviseToggle.textContent = revising ? 'Cancel' : 'Reopen and rule…';
    if (revising) {
      const { optionsNode, formNode } = questionEditControls(qq, isAdmin, applyRow);
      replace(reviseSlot, optionsNode, formNode);
    } else {
      replace(reviseSlot);
    }
  }
  const reviseToggle = isAdmin
    ? el('button', { class: 'btn btn-small', type: 'button', onclick: toggleRevise }, 'Reopen and rule…')
    : null;

  return el('li', { class: 'question-row question-withdrawn' },
    questionHead(qq, '×'),
    // The withdrawal note travels in the answer column (the mock and the
    // real route agree) — rendered dimmed, like the rest of the row.
    qq.answer ? el('div', { class: 'question-body' }, renderMarkdown(qq.answer)) : null,
    el('div', { class: 'question-caption muted', title: qq.answered_at ?? '' },
      `withdrawn by ${qq.answered_by ?? '—'} · ${fmtDateTime(qq.answered_at)}`),
    reviseToggle,
    reviseSlot);
}

// ---- the Questions section: every question one line that opens in place -----------------------------------------------------------
//
// THE ONE-LINE RULE (as workTaskRows.js): a one-line slot is a `.ppr-tx` with `data-one` and a `title` holding the full text.
// THE CONTENT follows the plan mock-up: all cards retain their separate header, an unanswered question sits under the same
// child card in the style of the ruled question but with the not-ruled state graphics, and on the main questions page the
// open ones are open by default and can be collapsed.
// web/tools/pprQuestionsDump.mjs sets every element below beside the mock-up's and the plan page beside the board, and lists
// what differs; style.css "the Questions section" carries the mock-up's declarations. WHAT FOLLOWS THE MOCK-UP: a ruled line and
// its opened card with its foot; what is INSIDE an opened open question (question in full, body, options as outlined boxes with
// a drawn radio ring, proposals, the ruling line straight in the card). WHAT DIFFERS FROM THE MOCK-UP'S OPEN CARD: an open
// question is a LINE in the ruled line's markup with the not-ruled graphics (the needs-you edge, "?"), opening to the opened
// card's frame. WHAT STAYS THE PRODUCT'S: the
// section is the kit's panel with its header bar; under it .surf.ppr-questions is a PACKAGE (no frame of its own) whose child
// is the card of the lines (.surf.ppr-qruled — on the plan page ONE card with the groups Open / Ruled / Withdrawn; on the
// board's "Waiting for a ruling" one card per scope).
// HOLDERS THAT DRAW NO BOX (display: contents in style.css): .ppr-qitem (one question: its line, plus what opens under it),
// .ppr-slot, .ppr-rows, .ppr-qslot, .ppr-qform. They keep one node per question for `ui.nodes` and the ids the callers
// look up, and add nothing to the layout — the lines lie in their card.
// WHERE THE MARKUP DIFFERS FROM A DRAWN MOCK-UP, BY NEED: an open question's option is a <label> around a real <input type=radio>
// (a mock-up draws a <div> and a <span>), so its text column is <span>s; the ruling input is a real <textarea> (one line
// high, growing with its text) where a mock-up draws a fake input. A caller's extra slot (a trail) opens inside the card.
// UNTRUSTED TEXT: a title, an option, a name or a time goes in as a text node; a body, a ruling and a proposal go through
// renderMarkdown (the one sanitising boundary), as on the card above.
// STATE: `ui` (newQuestionsUi) is kept by the caller across repaints — which ruled rows are open, the folds of the two groups,
// and the node drawn for each row OBJECT. A caller that swaps in the row a PATCH echoed (and leaves every other row object
// alone) therefore gets the other cards back untouched: a half-typed ruling, an open trail, an opened row all survive.

const str = (v) => (typeof v === 'string' ? v : v == null ? '' : String(v));
const one = (children, full, cls = '') => el('span', { class: `ppr-tx ${cls}`.trim(), 'data-one': '', title: str(full) }, children);

// "09:32" for a time of today, "Oct 20 09:32" for an older one - the viewer's own zone (`zone` overrides it, web/localTime.js),
// as the rows of the Tasks section say it. The stamp is read as before: the store's "YYYY-MM-DD HH:MM:SS" spelling is UTC.
function whenLabel(isoText, now, zone) {
  const text = str(isoText);
  const t = Date.parse(/^\d{4}-\d{2}-\d{2} \d{2}:\d{2}(:\d{2})?$/.test(text) ? `${text.replace(' ', 'T')}Z` : text);
  if (Number.isNaN(t)) return '—';
  return whenIn(t, now, zone);
}

// The title cut in two: the question's code ("Q4") in bold, then the rest. A title with no code is shown whole.
function titleParts(qq) {
  const title = str(qq.title);
  const code = questionCode(qq);
  return { title, code, rest: code ? title.slice(code.length).replace(/^[\s:—-]+/, '') : title };
}

// A tag follows the label after one space (the tag carries no margin).
function pprOptionTags(opt, isChosen) {
  return [
    opt.recommended ? [' ', el('span', { class: 'ppr-tag rec' }, 'recommended')] : null,
    isChosen ? [' ', el('span', { class: 'ppr-tag good' }, 'chosen')] : null,
  ];
}
// An option's text column: the label line with its tags, then the description line. `tag` is 'div' in a
// read-only option and 'span' inside an open card's <label>, which may hold phrasing content only (style.css draws both as blocks).
const pprOptionText = (opt, isChosen, tag = 'div') => el(tag, { class: 'ppr-qopt-text' },
  el(tag, { class: 'ppr-ol' }, str(opt?.label), pprOptionTags(opt ?? {}, isChosen)),
  opt?.body ? el(tag, { class: 'ppr-ob' }, linkifyText(str(opt.body), { fileLink: viewerFileLink })) : null);

const PPR_LOOK = {
  labels: { propose: 'Propose an answer', answer: 'Rule', reAnswer: 'Save new ruling', withdraw: 'Withdraw' },
  placeholder: (isAdmin) => (isAdmin ? 'Ruling (optional when an option is chosen)…' : 'Propose an answer for the admin to consider'),
  small: 'ppr-btn',
  primary: 'ppr-btn ppr-primary',
  withdrawForm: 'ppr-qwithdraw',
  radio: 'ppr-radio', // the real radio, drawn as a ring
  rows: '1', // the ruling input is one line high and grows with its text (style.css: field-sizing)
  slot: 'ppr-qmsg', // a message / the withdraw form: no box while empty
  option: (input, opt, isChosen) => el('label', { class: `ppr-qopt${isChosen ? ' chosen' : ''}` }, input, pprOptionText(opt, isChosen, 'span')),
  options: (nodes) => el('div', { class: 'ppr-qopts', role: 'radiogroup', 'aria-label': 'Options' }, nodes),
  // .ppr-qform draws no box: the ruling line lies straight in the card, the withdraw form and the message under it
  // "Attach image" joins the buttons of the ruling line (it sits with Rule / Propose / Withdraw, so an idle card
  // keeps its height), and `attach` (the ruling's current pictures in a revise, the pictures about to go) opens under the line only when it has any.
  // The line itself stays straight in the card, a direct child of the form.
  images: true,
  form: ({ input, propose, answer, withdraw, withdrawSlot, msg, attachBtn, attach }) => el('div', { class: 'ppr-qform' },
    el('div', { class: 'ppr-qanswer' }, input, answer, propose, withdraw, attachBtn),
    attach,
    withdrawSlot,
    msg),
};

// The decision memory a ruling produced, as an id chip ("decision <id>"); it opens the Memories tab, as the link
// chip it replaces did. The memory's own label, when the link carries one, is in the tooltip after the id.
function memoryChip(link) {
  const id = str(link.target_id);
  const label = str(link.target_label);
  return el('a', {
    class: 'ppr-ent ppr-ent-mem', href: '#/search?tab=memories', 'data-memory-id': id,
    title: `decision memory ${id}${label && label !== id ? ` — ${label}` : ''}`,
  }, `decision ${id.slice(0, 8)}`);
}

// The proposals of a question. `onAccept(proposalId)` (an open question, an admin) draws "accept as the ruling" on each;
// `always` draws the block for a question with none ("none yet"), which only an open card wants.
function pprProposals(qq, onAccept, now, always, zone) {
  const proposals = Array.isArray(qq.proposals) ? qq.proposals : [];
  if (!proposals.length && !always) return null;
  return el('div', { class: 'ppr-qprops' },
    el('div', { class: 'ppr-k' }, `${proposals.length} proposal${proposals.length === 1 ? '' : 's'}`),
    proposals.length
      ? proposals.map((p) => {
          const accepted = !!p.proposal_id && p.proposal_id === qq.accepted_proposal_id;
          const at = p.proposed_at ?? p.created_at;
          // who · when, one space, then the tag or the button (text and button in one block)
          return el('div', { class: `ppr-qprop${accepted ? ' accepted' : ''}` },
            el('div', { class: 'ppr-qprop-body' }, renderMarkdown(p.body)),
            questionImagesNode(p.attachments, 'on this proposal', { small: true, tight: true }),
            el('div', { class: 'ppr-muted ppr-small ppr-qprop-by', title: str(at) },
              `${p.proposed_by ?? p.authorId ?? '—'} · ${whenLabel(at, now, zone)} `,
              accepted ? el('span', { class: 'ppr-tag good' }, 'accepted') : null,
              onAccept && !accepted
                ? el('button', { class: 'ppr-btn', type: 'button', onclick: () => onAccept(p.proposal_id) }, 'accept as the ruling')
                : null));
        })
      : el('div', { class: 'ppr-muted ppr-small' }, 'none yet — any contributor may propose'));
}

const priorityWord = (qq) => (qq.priority == null ? null : PRIORITY_LABELS[Math.min(3, Math.max(0, Number(qq.priority) || 0))]);

// What the caller adds to a question: opts.actions(qq) -> { button, slot } | null. The plan page hands trail.js's
// "What did this cause" this way; the button joins the card's own actions, the slot opens under the card.
const extraFor = (qq, opts) => (typeof opts.actions === 'function' ? opts.actions(qq) ?? null : null);

let rowSeq = 0; // a DOM id for aria-controls: never reused, never built from a question's own text

// ---- an OPEN question: one line that opens in place to its card ---------------------------------------------------------------
// "A — words" cut into its letter and its words (an option's label), as a ruled line shows the chosen option.
const optionParts = (label) => { const m = /^(\S{1,3})\s+[—–-]\s+(.*)$/.exec(label); return m ? [el('b', {}, m[1]), ` ${m[2]}`] : label; };

// The middle cell of an open line: the recommended option (tagged), then how many proposals wait; with no recommended option
// the proposal count alone. Returns [nodes, full text for the tooltip].
export function openCell(qq) {
  const n = Array.isArray(qq.proposals) ? qq.proposals.length : 0;
  const count = n ? `${n} proposal${n === 1 ? '' : 's'}` : '';
  const opt = (Array.isArray(qq.options) ? qq.options : []).find((o) => o?.recommended);
  if (opt) {
    const label = str(opt.label);
    return [[el('span', { class: 'ppr-tag rec' }, 'recommended'), ' ', optionParts(label), count ? ` · ${count}` : null], `recommended: ${label}${count ? ` · ${count}` : ''}`];
  }
  return [count || 'no proposal yet', count || 'no proposal yet — any contributor may propose'];
}

// The card an open line opens to: the question in full, its body, the options (a real radio each), the proposals with "accept as
// the ruling", the ruling line, and a foot (asked when, tier, priority, the id; "What did this cause"; "Ask AI").
// `onProposals()` is called when a proposal is added, so the line's own count follows.
function openDetail(qq, isAdmin, applyRow, opts, now, onProposals) {
  const id = str(qq.question_id);
  const title = str(qq.title);
  const acceptMsg = el('div', { class: 'ppr-qmsg' });
  // Accept one proposal as it is: the pointer only — the server makes the proposal's own text the ruling (openQuestionNode above).
  async function acceptProposal(proposalId) {
    try {
      applyRow(await api.patch(`/api/work/questions/${encodeURIComponent(qq.question_id)}`, { chosen_proposal_id: proposalId }));
      notify('Proposal accepted.', { variant: 'success' }); // UX-NOTICES
    } catch (e) {
      replace(acceptMsg, notice('critical', friendlyMessage(e)));
    }
  }
  const onAccept = isAdmin ? acceptProposal : null;
  const proposalsSlot = el('div', { class: 'ppr-qslot' }, pprProposals(qq, onAccept, now, true, opts.zone));
  function onProposed(proposal) {
    qq.proposals = [...(qq.proposals ?? []), proposal]; // this card's own row: the next redraw of it shows the proposal too
    replace(proposalsSlot, pprProposals(qq, onAccept, now, true, opts.zone));
    onProposals?.();
  }
  const { optionsNode, formNode } = questionEditControls(qq, isAdmin, applyRow, onProposed, PPR_LOOK);
  const extra = extraFor(qq, opts);
  const priority = priorityWord(qq);
  const asked = [
    qq.created_at ? `asked ${whenLabel(qq.created_at, now, opts.zone)}` : 'not ruled yet',
    qq.tier != null ? `tier ${qq.tier}` : null,
    priority ? `priority ${priority}` : null,
  ].filter(Boolean).join(' · ');

  // The opened card's frame (.ppr-open, as an opened ruled question) with the needs-you edge of its line.
  return el('div', { class: 'ppr-open ppr-qopen ppr-qopen-waiting', 'data-question-id': id, 'data-state': 'needs-you' },
    el('p', { class: 'ppr-fulltitle' }, el('span', { class: 'ppr-k' }, 'Question in full'), title),
    raisedBySessionChip(qq),
    qq.body ? el('div', { class: 'ppr-qbody' }, renderMarkdown(qq.body)) : null,
    questionImagesNode(qq.attachments, 'from the asker', { opener: opts.opener }), // Under the question text, above the options
    optionsNode,
    acceptMsg,
    proposalsSlot,
    formNode,
    el('div', { class: 'ppr-qfoot' },
      el('span', { class: 'ppr-muted ppr-small', title: str(qq.created_at) }, `${asked} · `,
        el('span', { class: 'ppr-ent ppr-ent-question', title: id }, id.slice(0, 8))),
      extra?.button ?? null,
      askAIButton(qq)),
    extra?.slot ?? null);
}

// questionOpenRow(qq, isAdmin, applyRow, { ui?, actions?, now?, openLines? }) -> the question's node (.ppr-qitem): the line and,
// under it, the slot its card opens in. The line is the ruled line's markup with the not-ruled graphics (the needs-you edge, "?").
// `openLines: true` (the Questions board) starts every line OPENED; a line the reader collapsed stays collapsed (ui.shut).
// THE CARD IS BUILT ONCE and kept: collapsing a line hides it, so a half-typed ruling, a picked option and an open trail are
// still there when the line is opened again.
export function questionOpenRow(qq, isAdmin, applyRow, opts = {}) {
  const now = opts.now ?? new Date();
  const ui = opts.ui ?? null;
  const id = str(qq.question_id);
  const { title, code, rest } = titleParts(qq);
  const slotId = `ppr-q-${++rowSeq}`;
  const name = code || (title.length > 120 ? `${title.slice(0, 117)}…` : title);
  const middle = el('span', { class: 'ppr-c ppr-qruling' });
  const paintMiddle = () => { const [nodes, full] = openCell(qq); replace(middle, one(nodes, full)); };
  paintMiddle();
  const asked = qq.created_at ? `asked ${whenLabel(qq.created_at, now, opts.zone)}` : '';
  const tier = qq.tier != null ? `tier ${qq.tier}` : '';
  const row = el('div', {
    class: 'ppr-qrow ppr-qrow-open', role: 'button', tabindex: '0', 'aria-expanded': 'false', 'aria-controls': slotId,
    'aria-label': `Open question ${name}, waiting for a ruling`, 'data-question-id': id, 'data-state': 'needs-you',
  },
    el('span', { class: 'ppr-qm', 'aria-hidden': 'true' }, '?'),
    el('span', { class: 'ppr-t' }, one(code ? [el('b', {}, code), rest ? el('span', { class: 'ppr-rest-title' }, ` ${rest}`) : null] : title, title), imageMark(qq)),
    middle,
    el('span', { class: 'ppr-c ppr-w' }, one([asked, asked && tier ? ' ' : null, tier ? el('span', { class: 'ppr-tag' }, tier) : null],
      [qq.created_at ? `asked ${str(qq.created_at)}` : '', tier].filter(Boolean).join(' · '))));
  const slot = el('div', { class: 'ppr-slot', id: slotId });
  slot.hidden = true;
  let built = false;
  const openNow = () => {
    if (!built) { replace(slot, openDetail(qq, isAdmin, applyRow, opts, now, paintMiddle)); built = true; }
    row.setAttribute('aria-expanded', 'true');
    slot.hidden = false;
  };
  const closeNow = () => {
    row.setAttribute('aria-expanded', 'false');
    slot.hidden = true;
  };
  // ui.asking / ui.shut are this line's own sets: a question ruled from its opened card comes back as ONE closed ruled line
  // (ui.open is the ruled lines' set), not as an opened one.
  const toggle = () => {
    const open = row.getAttribute('aria-expanded') === 'true';
    if (open) { ui?.asking.delete(id); ui?.shut.add(id); closeNow(); } else { ui?.shut.delete(id); ui?.asking.add(id); openNow(); }
  };
  row.addEventListener('click', toggle);
  row.addEventListener('keydown', (e) => { if (e.key === 'Enter' || e.key === ' ') { e.preventDefault?.(); toggle(); } });
  if (ui?.asking.has(id) || (opts.openLines === true && !ui?.shut.has(id))) openNow();
  return el('div', { class: 'ppr-qitem ppr-qitem-open', 'data-question-id': id, 'data-status': 'open' }, row, slot);
}

// ---- a RULED or WITHDRAWN question: one line that opens in place ------------------------------------------------------------
// The ruling cell: the chosen option ("A" in bold, then its words) or, with none, the ruling's own text; a withdrawn
// question shows its withdrawal note (it travels in the answer column). Returns [nodes, full text for the tooltip].
export function rulingCell(qq) {
  const answer = str(qq.answer).replace(/\s+/g, ' ').trim();
  if (qq.status === 'withdrawn') return [answer ? `withdrawn: ${answer.slice(0, 300)}` : 'withdrawn', answer || 'withdrawn'];
  const opt = Number.isInteger(qq.chosen_option) ? (qq.options ?? [])[qq.chosen_option] : null;
  if (opt) {
    const label = str(opt.label);
    return [optionParts(label), answer ? `${label} — ${answer}` : label];
  }
  return [answer ? answer.slice(0, 300) : '—', answer || 'no ruling text'];
}

function ruledDetail(qq, isAdmin, applyRow, opts, now) {
  const withdrawn = qq.status === 'withdrawn';
  const id = str(qq.question_id);
  const produced = (qq.links ?? []).find((l) => l.relation === 'produced' && l.target_kind === 'memory');
  const extra = extraFor(qq, opts);
  // "Revise ruling…" / "Reopen and rule…" (an admin): a changed ruling is a re-answer — the same controls as an open card.
  const reviseSlot = el('div', { class: 'ppr-qrevise' });
  const closedLabel = withdrawn ? 'Reopen and rule…' : 'Revise ruling…';
  let revising = false;
  const reviseToggle = isAdmin
    ? el('button', { class: 'ppr-btn', type: 'button', 'aria-expanded': 'false', onclick: () => {
        revising = !revising;
        reviseToggle.textContent = revising ? 'Cancel' : closedLabel;
        reviseToggle.setAttribute('aria-expanded', String(revising));
        if (revising) {
          const { optionsNode, formNode } = questionEditControls(qq, isAdmin, applyRow, undefined, PPR_LOOK);
          replace(reviseSlot, optionsNode, formNode);
        } else {
          replace(reviseSlot);
        }
      } }, closedLabel)
    : null;
  const options = Array.isArray(qq.options) ? qq.options : [];
  return el('div', { class: 'ppr-open ppr-qopen', 'data-question-id': id },
    el('p', { class: 'ppr-fulltitle' }, el('span', { class: 'ppr-k' }, 'Question in full'), str(qq.title)),
    raisedBySessionChip(qq),
    qq.body ? el('div', { class: 'ppr-qbody' }, renderMarkdown(qq.body)) : null,
    // The asker's pictures are small in an opened ruled question; the ruling's are the wide ones (below)
    questionImagesNode(qq.attachments, 'from the asker', { small: true, opener: opts.opener }),
    options.length
      ? el('div', { class: 'ppr-qopts' }, options.map((opt, i) => {
          const chosen = !withdrawn && i === qq.chosen_option;
          return el('div', { class: `ppr-qopt readonly${chosen ? ' chosen' : ''}` },
            el('span', { class: `ppr-radio${chosen ? ' on' : ''}`, 'aria-hidden': 'true' }),
            pprOptionText(opt, chosen, 'div'));
        }))
      : null,
    qq.answer
      ? el('div', { class: 'ppr-qrtext' }, el('span', { class: 'ppr-k' }, withdrawn ? 'Withdrawal note' : 'Ruling text'), renderMarkdown(qq.answer))
      : null,
    withdrawn ? null : questionImagesNode(qq.answer_attachments, 'on the ruling', { opener: opts.opener }),
    pprProposals(qq, null, now, false, opts.zone),
    el('div', { class: 'ppr-qfoot' },
      el('span', { class: 'ppr-muted ppr-small', title: str(qq.answered_at) },
        `${withdrawn ? 'withdrawn' : 'ruled'} by ${qq.answered_by ?? '—'} · ${whenLabel(qq.answered_at, now, opts.zone)}${qq.tier != null ? ` · tier ${qq.tier}` : ''} · `,
        el('span', { class: 'ppr-ent ppr-ent-question', title: id }, id.slice(0, 8))),
      // the order: the decision memory, then "What did this cause"; the product's own two actions follow
      produced ? memoryChip(produced) : null,
      extra?.button ?? null,
      withdrawn ? null : askAIButton(qq),
      reviseToggle),
    reviseSlot,
    extra?.slot ?? null);
}

export function questionRuledRow(qq, isAdmin, applyRow, opts = {}) {
  const now = opts.now ?? new Date();
  const ui = opts.ui ?? null;
  const id = str(qq.question_id);
  const withdrawn = qq.status === 'withdrawn';
  const { title, code, rest } = titleParts(qq);
  const [ruling, rulingFull] = rulingCell(qq);
  const by = str(qq.answered_by) || '—';
  const slotId = `ppr-q-${++rowSeq}`;
  const name = code || (title.length > 120 ? `${title.slice(0, 117)}…` : title);
  const row = el('div', {
    class: `ppr-qrow${withdrawn ? ' ppr-qrow-withdrawn' : ''}`, role: 'button', tabindex: '0', 'aria-expanded': 'false', 'aria-controls': slotId,
    'aria-label': `Open ${withdrawn ? 'withdrawn' : 'ruled'} question ${name}`, 'data-question-id': id,
  },
    el('span', { class: 'ppr-qm', 'aria-hidden': 'true' }, withdrawn ? '×' : '✓'),
    el('span', { class: 'ppr-t' }, one(code ? [el('b', {}, code), rest ? el('span', { class: 'ppr-rest-title' }, ` ${rest}`) : null] : title, title), imageMark(qq)),
    el('span', { class: 'ppr-c ppr-qruling' }, one(ruling, rulingFull)),
    el('span', { class: 'ppr-c ppr-w' }, one(`${by} · ${whenLabel(qq.answered_at, now, opts.zone)}`, `${withdrawn ? 'withdrawn' : 'ruled'} by ${by} · ${str(qq.answered_at)}`)));
  const slot = el('div', { class: 'ppr-slot', id: slotId });
  slot.hidden = true;
  const openNow = () => {
    row.setAttribute('aria-expanded', 'true');
    replace(slot, ruledDetail(qq, isAdmin, applyRow, opts, now));
    slot.hidden = false;
  };
  const closeNow = () => {
    row.setAttribute('aria-expanded', 'false');
    replace(slot);
    slot.hidden = true;
  };
  const toggle = () => {
    const open = row.getAttribute('aria-expanded') === 'true';
    if (open) { ui?.open.delete(id); closeNow(); } else { ui?.open.add(id); openNow(); }
  };
  row.addEventListener('click', toggle);
  row.addEventListener('keydown', (e) => { if (e.key === 'Enter' || e.key === ' ') { e.preventDefault?.(); toggle(); } });
  if (ui?.open.has(id)) openNow();
  return el('div', { class: 'ppr-qitem', 'data-question-id': id, 'data-status': str(qq.status) }, row, slot);
}

// ---- the section ---------------------------------------------------------------------------------------------------------------
// ui: { open: Set(question ids of opened RULED / WITHDRAWN lines), asking: Set(ids of OPEN-question lines the reader opened),
//       shut: Set(ids of open-question lines the reader collapsed where they start opened), fold: Map(group -> open),
//       nodes: WeakMap(row object -> its node) }
export function newQuestionsUi() {
  return { open: new Set(), asking: new Set(), shut: new Set(), fold: new Map(), nodes: new WeakMap() };
}

// questionsSection(questions, isAdmin, applyRow, { ui, actions?, now? }) -> the Questions section's node.
//   ONE child card of three groups, one line per question: "Open" (by ordinal; the lines start closed), "Ruled" and "Withdrawn"
//   (folded), newest first.
export function questionsSection(questions, isAdmin, applyRow, opts = {}) {
  const ui = opts.ui ?? newQuestionsUi();
  const rows = (Array.isArray(questions) ? questions : []).filter((qq) => qq && typeof qq === 'object');
  const byOrdinal = (a, b) => (a.ordinal ?? 999) - (b.ordinal ?? 999);
  const newestFirst = (a, b) => (str(a.answered_at) < str(b.answered_at) ? 1 : str(a.answered_at) > str(b.answered_at) ? -1 : byOrdinal(a, b));
  const open = rows.filter((qq) => qq.status === 'open').sort(byOrdinal);
  const ruled = rows.filter((qq) => qq.status === 'answered').sort(newestFirst);
  const withdrawn = rows.filter((qq) => qq.status === 'withdrawn').sort(newestFirst);

  const drawn = (qq, make) => {
    let node = ui.nodes.get(qq);
    if (!node) { node = make(qq, isAdmin, applyRow, { ...opts, ui }); ui.nodes.set(qq, node); }
    return node;
  };
  const group = (key, tone, label, list, why, startsOpen, make = questionRuledRow) => {
    if (!list.length) return null;
    const det = el('details', { class: 'ppr-grp ppr-qgrp', 'data-group': key },
      el('summary', {},
        el('span', { class: `ppr-dot ${tone}`.trim() }),
        el('span', { class: 'ppr-glabel' }, label), // a fixed word ("Open", "Ruled", "Withdrawn"): not a one-line slot
        el('span', { class: 'ppr-n' }, String(list.length)),
        one(why, why, 'ppr-why')),
      el('div', { class: 'ppr-rows' }, list.map((qq) => drawn(qq, make))));
    // a group holding an opened row stays open
    det.open = ui.fold.has(key) ? ui.fold.get(key) : startsOpen || list.some((qq) => ui.open.has(str(qq.question_id)));
    det.addEventListener('toggle', () => { ui.fold.set(key, det.open); });
    return det;
  };
  const openGroup = group('open', 'warn', 'Open', open, 'waiting for a ruling · one line each, click to read and rule', true, questionOpenRow);
  const ruledGroup = group('ruled', 'good', 'Ruled', ruled, 'newest first · one line each, click to read', true);
  const withdrawnGroup = group('withdrawn', '', 'Withdrawn', withdrawn, 'not ruled · the note says why', false);
  // A package (.surf holding a card: no frame of its own) with ONE child card (.ppr-qruled: the card of one-line questions): the
  // "No open question." line when none waits, then the groups.
  return el('div', { class: 'surf ppr-questions' },
    el('div', { class: 'surf ppr-qruled' },
      open.length ? null : el('p', { class: 'ppr-muted ppr-small ppr-qnone' }, 'No open question.'),
      openGroup, ruledGroup, withdrawnGroup));
}

// Bring a question into view state inside a drawn section: its group opened, a ruled row opened. Returns the question's
// wrapper (.ppr-qitem) or null when it is not drawn.
export function revealQuestion(root, questionId) {
  const item = [...(root?.querySelectorAll?.('.ppr-qitem') ?? [])].find((n) => n.getAttribute('data-question-id') === questionId);
  if (!item) return null;
  for (let n = item.parentNode; n && n !== root; n = n.parentNode) if (n.tagName === 'DETAILS' && !n.open) n.open = true;
  const row = [...item.childNodes].find((n) => n.classList?.contains('ppr-qrow'));
  if (row && row.getAttribute('aria-expanded') !== 'true') row.dispatchEvent(new Event('click'));
  return item;
}
