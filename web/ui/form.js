// SPDX-License-Identifier: AGPL-3.0-or-later
// web/ui/form.js — form(), field(), slugField(), createCard(),
// editableCard(). SLUG_RE was defined identically three times (app.js's two
// modal forms, workspaces.js's create form) — one export here, later
// migration tasks delete the other two.
//
// Kit-only: imports only dom.js's el/replace/notice, nothing
// from a view.

import { el, replace, notice } from '../dom.js';

export const SLUG_RE = /^[a-z0-9][a-z0-9-]*$/;

// form(children, {onSubmit}) — the preventDefault()-then-call wiring every
// <form> in this app already repeats by hand.
export function form(children, { onSubmit } = {}) {
  const node = el('form', {}, children);
  if (onSubmit) {
    node.addEventListener('submit', (ev) => {
      ev.preventDefault();
      onSubmit(ev);
    });
  }
  return node;
}

// field(labelText, inputNode, {help}) — the label.field wrapper every form
// in this app already writes identically (`el('label', {class:'field'},
// el('span',{},labelText), inputNode)`), plus style.css's .field-help
// paragraph when a caller wants one (previously only spelled out ad hoc,
// e.g. workspaces.js's slug-permanence note).
export function field(labelText, inputNode, { help = null } = {}) {
  return el('label', { class: 'field' },
    el('span', {}, labelText),
    inputNode,
    help ? el('p', { class: 'field-help' }, help) : null);
}

// fieldError(fieldNode, message) — shows (a non-empty message) or clears
// (null/omitted) an inline error under a field() node: the field-level
// counterpart to a form's own shared notice/message slot. The
// acceptance line ("server 4xx -> the specific field's own error message,
// not just the generic notice slot") needs somewhere to put that message —
// this is it. Idempotent either way (clearing a field with no error is a
// no-op, re-showing one just updates the existing node's text) so callers
// can call it unconditionally on every input/submit without checking
// whether one is already there.
export function fieldError(fieldNode, message) {
  let errNode = fieldNode?.querySelector?.('.field-error');
  if (!message) { errNode?.remove(); return; }
  if (!fieldNode) return;
  if (!errNode) {
    errNode = el('p', { class: 'field-error' });
    fieldNode.append(errNode);
  }
  errNode.textContent = message;
}

// routeFieldError(e, routes) — `routes` maps an ApiError's own `code`
// (api.js's ApiError, e.g. "bad_slug", "exists") to the field() node that
// error is actually about. Returns true when the code was recognized (the
// message already landed on that field via fieldError() above, the caller
// shows nothing else); false when it wasn't (an unmapped code, or a plain
// non-ApiError throw) — the caller falls through to its own generic notice
// slot exactly as every call site already did before this existed. No
// magic field-name inference: the server's error shape (the curated
// {code, message}) never named a field of its own, so each call site's own
// routes map is the one place that association is made, deliberately
// explicit rather than guessed from message text.
export function routeFieldError(e, routes) {
  const target = e?.code ? routes[e.code] : null;
  if (!target) return false;
  fieldError(target, e.message);
  return true;
}

// slugField({value, placeholder, ariaLabel}) — SLUG_RE lifted out of its
// three verbatim copies. Returns {input, validate()}; validate() returns
// the trimmed value when it matches SLUG_RE, else null — the caller shows
// its own rejection message however that view already does (a modal's
// inline `msg` slot vs. workspaces.js's page-level `message`), since that
// varies by call site and isn't worth forcing into one shape here.
export function slugField({ value = '', placeholder = 'my-slug', ariaLabel = 'slug' } = {}) {
  const input = el('input', { type: 'text', class: 'mono', placeholder, spellcheck: 'false', value, 'aria-label': ariaLabel });
  function validate() {
    const v = input.value.trim();
    return SLUG_RE.test(v) ? v : null;
  }
  return { input, validate };
}

// createCard({title, fields, submitLabel, onCancel, onSubmit}) — the "+ New"
// slide-in card (a create card slides into the TOP of the list
// it creates into). This component only renders the card and wires
// submit/cancel + its own inline error message; actually inserting it at
// the top of a list is the caller's job, one keyedList().upsert(item, true)
// call once onSubmit's create call echoes back the new row. fields is an
// array of already-built field() nodes — each view's own field set differs
// too much to generalize further here.
//
// The migration rule ("Esc/Cancel collapses"): Escape anywhere in
// the card runs the same onCancel a click on the Cancel button would —
// wired once here rather than at every one of the 5+ call sites this card
// now has, so a future caller gets it for free instead of re-deriving it.
// A caller with no onCancel (shouldn't normally happen for a real create
// card, but honestly handled) just gets no Escape behavior, same as no
// Cancel button. The first field is also auto-focused — a create card that
// just slid into view with nothing focused would otherwise leave the next
// keystroke going nowhere.
export function createCard({ title = 'New', fields = [], submitLabel = 'Create', onCancel = null, onSubmit } = {}) {
  const message = el('div', {});
  const submitBtn = el('button', { class: 'btn btn-primary', type: 'submit' }, submitLabel);
  const cancelBtn = onCancel ? el('button', { class: 'btn', type: 'button', onclick: onCancel }, 'Cancel') : null;
  const formNode = form(
    [el('div', { class: 'form-row' }, fields, submitBtn, cancelBtn), message],
    {
      onSubmit: async () => {
        replace(message);
        submitBtn.disabled = true;
        try {
          await onSubmit();
        } catch (e) {
          replace(message, notice('critical', e?.message ?? 'Something went wrong.'));
        } finally {
          submitBtn.disabled = false;
        }
      },
    });
  const host = el('div', { class: 'card ui-card-create' }, el('h2', {}, title), formNode);
  if (onCancel) {
    host.addEventListener('keydown', (ev) => {
      if (ev.key === 'Escape') { ev.stopPropagation(); onCancel(); }
    });
  }
  const firstFocusable = host.querySelector('input, select, textarea');
  firstFocusable?.focus();
  return host;
}

// editableCard({renderView, renderEdit, startInEdit}) — the view/edit mode
// in-place flip. Starts in view mode; renderView(edit) builds
// the read-only content given an `edit` callback the caller wires to its own
// "Edit" button, renderEdit(cancel) builds the edit-mode content (typically
// a form()) given a `cancel` callback to flip back without saving. This
// component holds no server/save knowledge of its own — same "caller owns
// the data" shape as the rest of this file; a successful save just calls
// the same `cancel`-shaped flip-back after its own await resolves.
//
// `startInEdit` (default false) — for a card born because of an external
// trigger the user already acted on (workShared.js's statusControl: a
// status-select change that needs a closing note has nothing to "view"
// yet, the note doesn't exist until this form saves one), not a "click Edit
// on an existing thing" flow. renderView still has to be supplied (the
// flip-back destination after a successful save or Cancel) even though it
// isn't the first thing shown.
export function editableCard({ renderView, renderEdit, startInEdit = false } = {}) {
  const host = el('div', { class: 'card ui-editable-card' });
  function showView() { replace(host, renderView(showEdit)); }
  function showEdit() { replace(host, renderEdit(showView)); }
  if (startInEdit) showEdit(); else showView();
  return host;
}
