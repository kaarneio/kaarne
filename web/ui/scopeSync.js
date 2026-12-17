// SPDX-License-Identifier: AGPL-3.0-or-later
// web/ui/scopeSync.js — two windows, one scope slot.
//
// The scope lives in localStorage (kaarne.scope.v2, ui/scope.js), which every window of the same origin
// (a second desktop window, a second browser tab) shares. Writing it fires a `storage` event in the
// OTHER windows only — and nothing listened, so window A kept drawing workspace 1 while its chip, which
// reads the slot, said workspace 2, and A's next route re-persisted workspace 1 over B's pick.
//
//   bindScopeSync({ win, isOverride, onScope }) -> unbind
//     When another window changes the slot to a scope, onScope(scope) is called — unless isOverride()
//     says this window keeps its own: it was opened on an address that named a ?scope= and the user has
//     not picked one here since (app.js scopeOverride). A cleared slot (null / unparseable) is ignored:
//     a window never drops its workspace because another one signed out.
//
// Kit-only: no view import; `win` is the page's window by default (a test passes an EventTarget).

import { SCOPE_KEY, parseScope, scopeFromHash } from './scope.js';
import { isKeyEvent } from './prefs.js';

// True when `hash` names a scope of its own (a deep link, a reload of a scoped address).
export function hadAddressScope(hash) { return scopeFromHash(hash) != null; }

export function bindScopeSync({ win = globalThis.window, isOverride = () => false, onScope }) {
  if (!win || typeof win.addEventListener !== 'function' || typeof onScope !== 'function') return () => {};
  const handler = (ev) => {
    if (!isKeyEvent(ev.key, SCOPE_KEY)) return; // the read name (ui/prefs.js)
    const next = parseScope(ev.newValue);
    if (!next) return;
    if (isOverride()) return;
    onScope(next);
  };
  win.addEventListener('storage', handler);
  return () => win.removeEventListener('storage', handler);
}
