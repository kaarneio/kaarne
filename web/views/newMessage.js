// SPDX-License-Identifier: AGPL-3.0-or-later
// The Inbox's
// "New message" composer: the one free-form place a person starts a
// conversation with an agent. `@` picks the recipient (running agents first —
// recipientPicker.js), `#` inserts a Kaarne content reference, Send posts
// {text, newThread:true} to that agent and hands the new thread id to
// `onSent`, which opens it in the thread view; the agent's answer arrives there
// through the Inbox feed's ordinary polling.

import { el, replace, notice } from '../dom.js';
import { friendlyMessage } from '../api.js';
import { notify } from '../ui/notices.js'; // UX-NOTICES
import { attachMentionDropdown } from './mentionDropdown.js';
import { recipientChip, recipientLabel, sendToRecipient } from './recipientPicker.js';

export const NEW_MESSAGE_HINT = 'Type @ to pick an agent — running agents are listed first.';

// workspace: the slug whose agents and members `@` lists ('all' = every workspace).
// onSent(response): after a successful send ({threadId, ...}). onCancel(): the Cancel button.
// Returns { node, focus(), destroy() }.
export function newMessageView({ workspace, onSent = null, onCancel = null, recipient: initial = null } = {}) {
  let recipient = initial;
  let sending = false;

  const recipientSlot = el('div', { class: 'new-message-to' });
  const textarea = el('textarea', {
    class: 'composer-input new-message-input', rows: '4',
    placeholder: 'Write a message — @ picks the agent, # references kaarne content',
    'aria-label': 'New thread',
  });
  const sendBtn = el('button', { class: 'btn btn-primary', type: 'submit' }, 'Send');
  const cancelBtn = onCancel ? el('button', { class: 'btn', type: 'button', onclick: () => onCancel() }, 'Cancel') : null;
  const message = el('div', { class: 'new-message-status' });

  function paint() {
    replace(recipientSlot, recipient
      ? recipientChip(recipient, () => { recipient = null; paint(); textarea.focus(); })
      : el('span', { class: 'muted small new-message-hint' }, NEW_MESSAGE_HINT));
    sendBtn.disabled = sending || !recipient || !textarea.value.trim();
    textarea.placeholder = recipient
      ? `Message ${recipientLabel(recipient)} — # references kaarne content`
      : 'Write a message — @ picks the agent, # references kaarne content';
  }

  // Attached BEFORE this view's own keydown, so an open popup's Enter (pick) runs first and
  // marks the event handled (defaultPrevented) — the send binding below then leaves it alone.
  const mention = attachMentionDropdown(textarea, {
    workspace,
    address: (picked) => { recipient = picked; replace(message); paint(); },
  });

  const form = el('form', { class: 'composer-form new-message-form' },
    el('div', { class: 'new-message-head' }, el('h3', { class: 'new-message-title' }, 'New thread'), recipientSlot),
    textarea,
    message,
    el('div', { class: 'composer-actions' }, cancelBtn, sendBtn));

  form.addEventListener('submit', async (ev) => {
    ev.preventDefault();
    const text = textarea.value.trim();
    if (sending) return;
    if (!recipient) { replace(message, notice('warning', 'Pick who this goes to: type @ and choose an agent.')); return; }
    if (!text) { replace(message, notice('warning', `Write something for ${recipientLabel(recipient)} first.`)); return; }
    sending = true;
    paint();
    replace(message);
    try {
      const res = await sendToRecipient(recipient, text);
      textarea.value = '';
      notify(`Message sent to ${recipientLabel(recipient)}.`, { variant: 'success' }); // UX-NOTICES
      onSent?.(res, recipient);
    } catch (e) {
      replace(message, notice('critical', friendlyMessage(e)));
      notify(friendlyMessage(e), { variant: 'error' }); // UX-NOTICES
    } finally {
      sending = false;
      paint();
    }
  });
  textarea.addEventListener('input', () => paint());
  textarea.addEventListener('keydown', (ev) => {
    if (ev.defaultPrevented) return;
    if (ev.key === 'Enter' && !ev.shiftKey) { ev.preventDefault(); form.requestSubmit(); }
  });

  paint();
  const node = el('div', { class: 'new-message' }, form);
  return {
    node,
    focus: () => textarea.focus(),
    destroy: () => mention.detach(),
  };
}
