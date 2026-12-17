// SPDX-License-Identifier: AGPL-3.0-or-later
// web/ui/tabRoute.js — "which route am I drawing for?".
//
// The live tab's route is the address bar (location.hash) and the scope slot in localStorage. A pinned
// tab (tabs.js, opened by ctrl/middle-click or ctx.openTab) has neither: it owns a route object
// { hash, scope, navigate(hash), replace(hash) } (pinnedTab.js). Views were written against the address
// (hashQuery(), location.hash, workScope()), so rather than editing each one, the kit functions they
// already call resolve through here: while a pinned tab mounts, renders or handles an event, THAT tab's
// route is the current one, and `routeHash()` / `workScope()` / `navigateHash()` answer for it.
//
// "Current" is a small stack of tokens (not a single slot) so overlapping windows unwind in any order:
//   enter(route)  -> release()      route: a pinned tab's route object, or null for the live tab
// The top token wins. `enter(null)` is what the live router pushes around its own render so a pinned
// tab's in-flight render cannot be mistaken for it. Event handlers inside a pinned tab are covered by
// pinnedTab.js's capture listener (enter + release on the next timer tick: dispatch is synchronous).
//
// Known limit (disclosed in the task note): code that reads the route AFTER an await, with another tab's
// window opened in between, sees that other window. Views read the route at the top of render(), which
// is inside the window.
//
// Kit-only: no DOM, no view import.

const stack = [];

export function enter(route) {
  const token = { route: route ?? null };
  stack.push(token);
  return function release() {
    const i = stack.lastIndexOf(token);
    if (i >= 0) stack.splice(i, 1);
  };
}

// The pinned tab's route currently in force, or null (the live tab: the address).
export function currentRoute() {
  return stack.length ? stack[stack.length - 1].route : null;
}

// Run `fn` with `route` current; a promise result keeps the window open until it settles.
export function runIn(route, fn) {
  const release = enter(route);
  let result;
  try {
    result = fn();
  } catch (e) {
    release();
    throw e;
  }
  if (result && typeof result.then === 'function') {
    return result.then((v) => { release(); return v; }, (e) => { release(); throw e; });
  }
  release();
  return result;
}

// The hash the view being drawn belongs to: the pinned tab's own, else the address.
export function routeHash() {
  const r = currentRoute();
  if (r) return r.hash;
  return typeof location !== 'undefined' ? location.hash : '';
}

// The scope of the pinned tab being drawn: { scope } (scope may be null: nothing known), or null when
// the live tab is current (the caller then reads the address / storage as it always did).
export function pinnedScope() {
  const r = currentRoute();
  return r ? { scope: r.scope ?? null } : null;
}

// Go to `hash`: re-route the pinned tab being handled, else change the address (the live tab).
export function navigateHash(hash) {
  const r = currentRoute();
  if (r) r.navigate(hash);
  else location.hash = hash;
}

// Rewrite the current route's hash without navigating (no re-render, no history entry): a pinned tab's
// own route, else history.replaceState on the address. Never throws (no history: the hash just stays).
export function replaceHash(hash) {
  const r = currentRoute();
  if (r) { r.replace(hash); return; }
  try {
    if (typeof history !== 'undefined' && typeof history.replaceState === 'function') history.replaceState(history.state, '', hash);
  } catch { /* the address stays as it is */ }
}

// The route object of the pinned tab whose DOM contains `node`, or null (the live tab, or no tab).
export function routeOfNode(node) {
  for (let n = node; n; n = n.parentNode) if (n.__pinnedRoute) return n.__pinnedRoute;
  return null;
}
