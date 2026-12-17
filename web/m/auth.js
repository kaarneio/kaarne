// SPDX-License-Identifier: AGPL-3.0-or-later
// web/m/auth.js — the phone page's sign-in.
//
// A phone signs in with a device token it got by typing a pairing code. The
// token lives in localStorage (a deliberate exception to api.js's
// sessionStorage rule — device tokens only) so it survives
// a discarded tab. api.js itself is not changed: before the first call this
// module hands the stored token to api.js through setToken(), and api.js keeps
// sending it as `Authorization: Bearer` exactly as it does for the desktop.
//
// The token is never put in a URL, a hash or a query string. The PAIRING CODE
// may arrive in the hash (`#/pair?code=…`, the address the desktop's QR code
// carries): it is read once, put in the code field, and the caller
// (app.js) removes it from the address bar with a history replace. It is never
// logged and never stored (no localStorage / sessionStorage).

import { api, ApiError, setToken, clearToken, clearRequestCache } from '../api.js';
import { el, replace, notice } from '../dom.js';
import { form, field } from '../ui/form.js';
import { pref } from '../ui/prefs.js';
import { REVOKED_MESSAGE, messageFor } from './net.js';

export const TOKEN_KEY = 'kaarne.m.deviceToken';
export const LABEL_KEY = 'kaarne.m.deviceLabel';
// Why this phone was last sent to pairing, kept across a reload so the
// pairing page can still say it (never a token or a code — a sentence for a person).
export const SIGNED_OUT_KEY = 'kaarne.m.signedOutReason';

const tokenPref = pref(TOKEN_KEY);
const labelPref = pref(LABEL_KEY);
const signedOutPref = pref(SIGNED_OUT_KEY);

const NEW_CODE_HINT = 'Ask an admin for a new code (Settings → Devices → New code).';
export const LOST_MESSAGE = `This device's sign-in was lost: no token is stored on this phone any more. ${NEW_CODE_HINT}`;

// The sentence for a 401, from the reason the server put in the body or, without one,
// from the expiry this page last saw (`knownExpiresAt`). Pure.
export function signedOutMessage(err, { knownExpiresAt = null, now = Date.now(), formatDate = (iso) => iso } = {}) {
  const reason = err && typeof err.reason === 'string' ? err.reason : null;
  if (reason === 'device_revoked') return `This device was revoked on the desktop. ${NEW_CODE_HINT}`;
  if (reason === 'device_owner_revoked') return 'The member this device belongs to was removed. Ask an admin.';
  const expiresAt = reason === 'device_expired' ? (err.expiresAt ?? knownExpiresAt) : knownExpiresAt;
  const at = expiresAt ? Date.parse(expiresAt) : NaN;
  if (reason === 'device_expired' || (Number.isFinite(at) && at <= now)) {
    return expiresAt
      ? `This device's pairing expired on ${formatDate(expiresAt)}. ${NEW_CODE_HINT}`
      : `This device's pairing expired. ${NEW_CODE_HINT}`;
  }
  return REVOKED_MESSAGE;
}

export function rememberSignOut(reason) { storageOk(() => signedOutPref.set(reason || null), null); }
export function lastSignOut() { return storageOk(() => signedOutPref.get(), null); }
// A device name is stored at pairing and kept: a phone with a name but no token was paired here before.
export function wasPaired() { return Boolean(storageOk(() => labelPref.get(), null)); }

function storageOk(fn, fallback) {
  try { return fn(); } catch { return fallback; } // storage disabled: behave as "no token"
}

export function storedToken() {
  return storageOk(() => tokenPref.get(), null);
}

// Before the first api call: put the stored token where api.js reads it.
export function adoptStoredToken() {
  const t = storedToken();
  if (t) setToken(t);
  return t;
}

// Forget the token everywhere (phone storage, api.js, its read cache).
export function dropToken() {
  tokenPref.set(null);
  clearToken();
  clearRequestCache();
}

// A 401 may drop only the token that
// was refused. `usedToken` is the one the failed request carried. When the stored
// token is a DIFFERENT one (another tab paired again, or the desktop's "New code"
// was redeemed there), this tab adopts it instead of deleting it: 'adopted'.
// Otherwise the stored token is the refused one (or there is none): it is dropped
// exactly as dropToken() does: 'dropped'. "Forget this device" keeps dropToken().
export function dropTokenIfCurrent(usedToken) {
  const stored = storedToken();
  if (stored && stored !== usedToken) {
    setToken(stored);
    clearRequestCache();
    return 'adopted';
  }
  dropToken();
  return 'dropped';
}

// 'abcd 2345' / 'ABCD-2345' → 'ABCD2345'. The code alphabet has no look-alike
// characters, so upper-casing a typed code never changes its meaning.
export function normalizeCode(code) {
  return String(code ?? '').replace(/[\s-]+/g, '').toUpperCase();
}

// '#/pair?code=abcd-2345' → 'ABCD2345'. '' for any other hash, for a missing
// code, and for one that is not plain letters and digits (the typed field is
// then simply empty). Pure: reads nothing but its argument.
export function codeFromHash(hash) {
  const h = String(hash ?? '');
  const q = h.indexOf('?');
  if (q < 0) return '';
  if (h.slice(0, q).replace(/^#/, '').replace(/\/+$/, '') !== '/pair') return '';
  const code = normalizeCode(new URLSearchParams(h.slice(q + 1)).get('code'));
  return /^[A-Z0-9]{1,16}$/.test(code) ? code : '';
}

// The shape every view reads as ctx.me. `device` is null for a principal token
// (the mock and a desktop browser); on the phone it always carries the row.
export function normalizeMe(raw) {
  const r = raw ?? {};
  return {
    slug: r.slug ?? null,
    label: r.label ?? r.slug ?? '',
    isAdmin: r.isAdmin === true,
    workspaces: Array.isArray(r.workspaces) ? r.workspaces : [],
    device: r.device ? { id: r.device.id ?? null, label: r.device.label ?? '', expiresAt: r.device.expiresAt ?? null } : null,
  };
}

export async function loadMe() {
  return normalizeMe(await api.get('/api/me', { fresh: true }));
}

// POST {code, label}; store the token the server answers with; load ctx.me.
export async function pair({ code, label }) {
  // A stale token from an earlier pairing must not ride along on this call.
  clearToken();
  clearRequestCache();
  const res = await api.post('/api/devices/pair', { code: normalizeCode(code), label: String(label ?? '').trim() });
  if (!res || typeof res.token !== 'string' || !res.token) {
    throw new ApiError(0, 'bad_response', 'The server did not return a device token.');
  }
  tokenPref.set(res.token);
  setToken(res.token);
  clearRequestCache();
  rememberSignOut(null); // signed in again: the old reason no longer applies
  return loadMe();
}

// A device that was revoked or has expired: forget it and say why.
export function isUnauthorized(err) {
  return err instanceof ApiError && err.status === 401;
}

export async function forgetThisDevice() {
  try {
    await api.post('/api/devices/self/forget');
  } finally {
    dropToken();
  }
}

export function guessDeviceLabel(userAgent) {
  const ua = String(userAgent ?? '');
  if (/Sailfish/i.test(ua)) return 'Sailfish phone';
  if (/Android/i.test(ua)) return 'Android phone';
  if (/Linux/i.test(ua)) return 'Linux phone';
  return 'My phone';
}

// #/pair — code (prefilled when the QR address carried it), device name, Connect. `reason` is why the person is here
// (revoked / expired / forgotten); it is a notice, never part of the URL.
export function renderPair(container, { reason = null, onPaired, userAgent = '', initialCode = '' } = {}) {
  const message = el('div', { 'aria-live': 'polite' });
  const codeInput = el('input', {
    type: 'text', class: 'mono m-code-input', name: 'code', maxlength: '16',
    autocomplete: 'off', autocapitalize: 'characters', autocorrect: 'off', spellcheck: 'false',
    placeholder: 'ABCD2345', 'aria-label': 'Pairing code',
    value: normalizeCode(initialCode), // from the QR address; the device name is still typed
  });
  const labelInput = el('input', {
    type: 'text', name: 'label', maxlength: '40', autocomplete: 'off',
    value: storageOk(() => labelPref.get(), null) || guessDeviceLabel(userAgent),
    'aria-label': 'Device name',
  });
  const connect = el('button', { class: 'btn btn-primary m-wide-btn', type: 'submit' }, 'Connect');

  const node = form([
    field('Pairing code', codeInput, { help: 'Shown on the desktop dashboard: Settings → Devices → Pair a phone.' }),
    field('Device name', labelInput),
    connect,
    message,
  ], {
    onSubmit: async () => {
      replace(message);
      const code = normalizeCode(codeInput.value);
      const label = labelInput.value.trim();
      if (!code) { replace(message, notice('warning', 'Type the pairing code first.')); return; }
      if (!label) { replace(message, notice('warning', 'Give this phone a name.')); return; }
      connect.disabled = true;
      try {
        const me = await pair({ code, label });
        labelPref.set(label);
        onPaired?.(me);
      } catch (e) {
        replace(message, notice('critical', messageFor(e)));
        connect.disabled = false;
      }
    },
  });

  replace(container,
    el('div', { class: 'card m-pair' },
      el('h2', {}, 'Connect this phone'),
      reason ? notice('warning', reason) : null,
      node));
  return { dispose() {} };
}

export { REVOKED_MESSAGE };
