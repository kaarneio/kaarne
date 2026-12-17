// SPDX-License-Identifier: AGPL-3.0-or-later
// web/ui/dialog.js — modal(), confirm(), toast(). dom.js's own openModal()
// (the switcher's quick-create dialogs, its first and so-far-only use) gets
// a real successor here: focus trapped inside the dialog, the caller's
// previously-focused element restored on close, and the rest of the page
// marked `inert` while a dialog is open (openModal() never did any of the
// three). confirm() lifts workspaces.js's own type-the-slug-to-confirm gate
// (openDeleteConfirm) into a reusable primitive so the next destructive
// action gets it for free instead of hand-rolling its own card + input +
// disabled-button dance. toast() is new: a persistent aria-live region —
// nothing in this app announces a background mutation's outcome today,
// every call site either blocks on its own inline message slot or says
// nothing at all.
//
// Kit-only: imports only dom.js's el/replace, nothing from a
// view.

import { el } from '../dom.js';

const FOCUSABLE = 'a[href], button:not([disabled]), input:not([disabled]), select:not([disabled]), textarea:not([disabled]), [tabindex]:not([tabindex="-1"])';

// How many dialogs are open right now. #app is inert while ANY is — a nested
// dialog (a confirm() raised from inside a modal) closing must not lift the
// inert the outer one still needs, so it is counted, not toggled.
let openDialogs = 0;

function focusableIn(dialog) {
  return [...dialog.querySelectorAll(FOCUSABLE)].filter((n) => n.offsetParent !== null);
}

function trapFocus(dialog) {
  function onKeydown(ev) {
    if (ev.key !== 'Tab') return;
    const nodes = focusableIn(dialog);
    if (!nodes.length) return;
    const first = nodes[0];
    const last = nodes[nodes.length - 1];
    if (ev.shiftKey && document.activeElement === first) { ev.preventDefault(); last.focus(); }
    else if (!ev.shiftKey && document.activeElement === last) { ev.preventDefault(); first.focus(); }
  }
  dialog.addEventListener('keydown', onKeydown);
  return () => dialog.removeEventListener('keydown', onKeydown);
}

// modal(titleText, contentNode, {onClose}) — same shape as dom.js's
// openModal() (returns a close() function; Escape and backdrop-click both
// close), plus the focus-trap/restore/inert triad neither it nor any call
// site added on their own. onClose fires exactly once, on every path a
// dialog can end (the × button, Escape, backdrop click, or a caller-driven
// close() — e.g. confirm() below closing itself once settled).
export function modal(titleText, contentNode, { onClose, className = '' } = {}) {
  const previouslyFocused = document.activeElement;
  const appRoot = document.getElementById('app');
  const closeBtn = el('button', { class: 'modal-close', type: 'button', 'aria-label': 'Close' }, '×');
  const dialog = el('div', { class: className ? `modal-dialog ${className}` : 'modal-dialog', role: 'dialog', 'aria-modal': 'true', 'aria-label': titleText },
    el('div', { class: 'modal-header' }, el('h2', {}, titleText), closeBtn),
    contentNode);
  const overlay = el('div', { class: 'modal-overlay' }, dialog);

  let closed = false;
  let untrap;
  function close() {
    if (closed) return;
    closed = true;
    overlay.removeEventListener('keydown', onKeydown);
    untrap?.();
    overlay.remove();
    openDialogs = Math.max(0, openDialogs - 1);
    if (appRoot && openDialogs === 0) appRoot.removeAttribute('inert');
    if (previouslyFocused instanceof HTMLElement && previouslyFocused.isConnected) previouslyFocused.focus();
    onClose?.();
  }
  function onKeydown(ev) { if (ev.key === 'Escape') close(); }

  overlay.addEventListener('click', (ev) => { if (ev.target === overlay) close(); });
  overlay.addEventListener('keydown', onKeydown);
  closeBtn.addEventListener('click', close);
  untrap = trapFocus(dialog);

  document.body.append(overlay);
  openDialogs++;
  // inert (not just aria-hidden): keeps the whole background out of both
  // the tab order and assistive-tech's reading order while the dialog is
  // the only thing that should be interactive.
  if (appRoot) appRoot.setAttribute('inert', '');
  (focusableIn(dialog)[0] ?? dialog).focus();
  return close;
}

// confirm({title, body, confirmLabel, cancelLabel, danger, typeToConfirm}) —
// returns a Promise<boolean>: true only if the confirm button was actually
// clicked (with typeToConfirm satisfied, when given), false for every other
// way the dialog can end (Cancel, Escape, backdrop click, × button).
// typeToConfirm is workspaces.js's openDeleteConfirm gate verbatim: the
// confirm button stays disabled until the input's value exactly matches
// that string.
export function confirm({
  title, body = null, confirmLabel = 'Confirm', cancelLabel = 'Cancel', danger = false, typeToConfirm = null, variant = null,
} = {}) {
  return new Promise((resolve) => {
    let settled = false;
    let close;
    function settle(value) {
      if (settled) return;
      settled = true;
      resolve(value);
      close();
    }

    const typedInput = typeToConfirm
      ? el('input', {
          type: 'text', class: 'mono', placeholder: typeToConfirm, spellcheck: 'false',
          'aria-label': `Type ${typeToConfirm} to confirm`,
        })
      : null;
    const confirmBtn = el('button', {
      class: danger ? 'btn btn-danger' : 'btn btn-primary',
      type: 'button',
      disabled: Boolean(typeToConfirm),
      onclick: () => settle(true),
    }, confirmLabel);
    if (typedInput) {
      typedInput.addEventListener('input', () => { confirmBtn.disabled = typedInput.value.trim() !== typeToConfirm; });
    }
    // cancelLabel null = an acknowledge-only blocking notice (just the one button).
    const cancelBtn = cancelLabel == null ? null : el('button', { class: 'btn', type: 'button', onclick: () => settle(false) }, cancelLabel);

    const content = el('div', { class: 'ui-confirm-body' },
      body ? el('p', {}, body) : null,
      typedInput ? el('label', { class: 'field' }, el('span', {}, `Type ${typeToConfirm} to confirm`), typedInput) : null,
      el('div', { class: 'form-row ui-confirm-actions' }, confirmBtn, cancelBtn));

    // Enter submits once the (optional) type-to-confirm gate is satisfied —
    // on top of modal()'s own Escape-to-close, which resolves this as a
    // cancel via onClose below.
    content.addEventListener('keydown', (ev) => {
      if (ev.key === 'Enter' && !confirmBtn.disabled && ev.target.tagName !== 'BUTTON') { ev.preventDefault(); settle(true); }
    });

    // variant (UX-NOTICES' blocking notice): the dialog carries the notice's state bar.
    close = modal(title, content, { onClose: () => settle(false), className: variant ? `ui-notice-blocking ui-notice-${variant}` : '' });
  });
}

// --- toast ------------------------------------------------------------------
// UX-NOTICES: toast() / mountToastRegion() moved to ui/notices.js (the one notice
// system: top-of-page stack, progress-to-close, hover pause, undo slot). They are
// re-exported here so every existing import keeps working.
export { notify, notifyBlocking, toast, mountToastRegion } from './notices.js';
