// SPDX-License-Identifier: AGPL-3.0-or-later
// web/ui/notices.js — the ONE notice system. It is the
// old dialog.js toast() grown up, not a second helper: dialog.js re-exports
// toast / mountToastRegion from here, so every existing call site (members,
// channelAdmin, endpoints, the board's delete, the phone shell…) keeps working
// and now gets the new behaviour for free.
//
//   notify(message, { variant, duration, action, undo, id })  -> dismiss()
//   notifyBlocking({ title, body, variant, confirmLabel, cancelLabel })  -> Promise<boolean>
//
// - Top-of-page stack in a persistent aria-live="polite" role="status" region.
// - Variants success | info | warning | error (the old kinds good / critical /
//   neutral are accepted and mapped). State is a glyph + the card's 3px bar,
//   never a frame.
// - Auto-dismiss with a VISIBLE progress-to-close: the card's 3px bar IS the
//   progress bar (CSS animation, --notice-ms). Hovering or focusing the card
//   pauses both the timer and the bar (data-paused); leaving resumes with the
//   time that was left. Clicking the card dismisses it. duration <= 0 stays
//   until dismissed (no bar animation).
// - Optional action slot (`action: {label, run}` or the `undo` shorthand): a
//   button on the card; it runs once, dismisses the notice, and a throw becomes
//   an error notice.
// - `id` de-duplicates: a notice with the same id replaces the earlier one
//   (repeated saves do not pile up).
// - The darkened backdrop belongs to the BLOCKING kind only (confirm-style, a
//   real modal); notify() never creates one.
//
// Kit-only like dialog.js: imports dom.js and (lazily, for the blocking kind)
// dialog.js — nothing from a view.

import { el } from '../dom.js';

const GLYPH = { success: '✓', info: '▸', warning: '⚠', error: '✕' };
// Old toast() kinds → the four variants.
const LEGACY_KIND = { good: 'success', critical: 'error', neutral: 'info' };
// A failure is allowed to linger longer than a confirmation.
export const DEFAULT_MS = { success: 4000, info: 5000, warning: 7000, error: 9000 };
export const MAX_VISIBLE = 4;

export function variantOf({ variant, kind } = {}) {
  const v = variant ?? kind ?? 'info';
  const mapped = LEGACY_KIND[v] ?? v;
  return mapped in GLYPH ? mapped : 'info';
}

// The region must exist in the DOM BEFORE the first message goes into it —
// assistive tech only announces changes to a live region it already knows
// about. The shell (web/app.js) mounts it once at boot; notify() still creates
// it lazily and the shell's mount adopts that one. It lives on <body>, outside
// #app, so a dialog's inert on #app never mutes it.
let liveRegion = null;
export function mountToastRegion() {
  if (liveRegion && liveRegion.isConnected) return liveRegion;
  liveRegion = el('div', { class: 'ui-toast-region', role: 'status', 'aria-live': 'polite' });
  document.body.append(liveRegion);
  return liveRegion;
}

// The old name: dialog.js re-exports it; ~30 call sites use it with kind: good | critical | …
export const toast = (message, opts) => notify(message, opts);

const byId = new Map(); // notice id -> dismiss()

// A notice is a courtesy layer: whatever goes wrong while drawing one (a page without a body, a stub
// document) must never turn a finished action into a failed one.
export function notify(message, opts = {}) {
  try {
    return draw(message, opts);
  } catch {
    const noop = () => {};
    noop.node = null;
    return noop;
  }
}

function draw(message, opts) {
  const variant = variantOf(opts);
  const duration = opts.duration ?? DEFAULT_MS[variant];
  const action = opts.undo
    ? { label: 'Undo', run: opts.undo, ...(opts.action ?? {}) }
    : opts.action ?? null;

  const closeBtn = el('button', { class: 'ui-toast-close', type: 'button', 'aria-label': 'Dismiss' }, '×');
  const actionBtn = action
    ? el('button', { class: 'btn btn-small ui-toast-action', type: 'button' }, action.label ?? 'Undo')
    : null;
  const bar = el('div', { class: 'ui-toast-bar', 'aria-hidden': 'true' });
  // CSSOM, not a style attribute: the dashboard CSP is `style-src 'self'`, which blocks inline style attributes.
  if (duration > 0) bar.style.setProperty('--notice-ms', `${duration}ms`);
  const node = el('div', { class: `ui-toast ui-toast-${variant}`, 'data-variant': variant, 'data-timed': duration > 0 ? 'true' : 'false' },
    el('span', { class: 'ui-toast-glyph', 'aria-hidden': 'true' }, GLYPH[variant]),
    el('span', { class: 'ui-toast-message' }, message),
    actionBtn,
    closeBtn,
    bar);

  let timer = null;
  let remaining = duration;
  let startedAt = 0;
  let hovered = false;
  let focused = false;
  let gone = false;

  function dismiss() {
    if (gone) return;
    gone = true;
    clearTimeout(timer);
    timer = null;
    node.remove();
    if (opts.id && byId.get(opts.id) === dismiss) byId.delete(opts.id);
  }
  function arm() {
    if (duration <= 0 || gone || timer != null) return;
    startedAt = Date.now();
    timer = setTimeout(dismiss, Math.max(0, remaining));
    node.removeAttribute('data-paused');
  }
  function hold() {
    if (timer == null) return;
    clearTimeout(timer);
    timer = null;
    remaining -= Date.now() - startedAt;
    node.setAttribute('data-paused', 'true');
  }
  const setHeld = () => { if (hovered || focused) hold(); else arm(); };

  node.addEventListener('mouseenter', () => { hovered = true; setHeld(); });
  node.addEventListener('mouseleave', () => { hovered = false; setHeld(); });
  node.addEventListener('focusin', () => { focused = true; setHeld(); });
  node.addEventListener('focusout', () => { focused = false; setHeld(); });
  node.addEventListener('click', dismiss);
  closeBtn.addEventListener('click', dismiss);
  if (actionBtn) {
    actionBtn.addEventListener('click', async (ev) => {
      ev.stopPropagation?.();
      dismiss();
      try { await action.run?.(); } catch (e) { notify(e?.message || 'That did not work.', { variant: 'error' }); }
    });
  }

  if (opts.id) byId.get(opts.id)?.();
  const host = mountToastRegion();
  host.append(node);
  if (opts.id) byId.set(opts.id, dismiss);
  // The oldest give way, so a burst of actions never pushes the stack off screen.
  const live = host.querySelectorAll('.ui-toast');
  for (let i = 0; i < live.length - MAX_VISIBLE; i++) live[i].remove();
  arm();
  dismiss.node = node;
  return dismiss;
}

// The blocking kind: a confirm-style notice that needs an answer, shown as a
// real modal — the ONLY notice that darkens the page. cancelLabel: null makes
// it an acknowledge-only ("OK") notice.
export async function notifyBlocking({
  title, body = null, variant = 'warning', confirmLabel = 'OK', cancelLabel = 'Cancel', danger = false,
} = {}) {
  const dialogs = await import('./dialog.js');
  return dialogs.confirm({ title, body, confirmLabel, cancelLabel, danger, variant: variantOf({ variant }) });
}
