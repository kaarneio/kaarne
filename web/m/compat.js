// SPDX-License-Identifier: AGPL-3.0-or-later
// web/m/compat.js — the one place the phone page papers over an older browser
// (the Sailfish browser is an older Gecko of unknown version).
//
// web/api.js (not edited by this task) calls AbortSignal.timeout() on every
// request. That static method is newer than AbortController itself: an engine
// without it would throw a TypeError before the first request leaves the page.
// installCompat() adds a small stand-in ONLY where the method is missing, so a
// current browser is never touched. Without AbortController at all there is
// nothing to abort with, so the stand-in returns no signal and the request just
// has no client-side timeout.

export function installCompat(win = globalThis) {
  const added = [];
  const Signal = win.AbortSignal;
  if (Signal && typeof Signal.timeout === 'function') return added;
  const timeout = (ms) => {
    if (typeof win.AbortController !== 'function') return undefined;
    const controller = new win.AbortController();
    setTimeout(() => controller.abort(), ms);
    return controller.signal;
  };
  if (Signal) {
    Signal.timeout = timeout;
  } else {
    win.AbortSignal = { timeout };
  }
  added.push('AbortSignal.timeout');
  return added;
}
