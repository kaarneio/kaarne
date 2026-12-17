// SPDX-License-Identifier: AGPL-3.0-or-later
// web/pinnedTab.js — a pinned tab that owns its address and its scope.
//
// tabs.js keeps the strip; app.js knows the route table. This is the piece between them: it mounts one
// view into a pinned tab's node and gives that tab
//   - its OWN hash, always carrying ?scope=<scope> (stamped when the tab opens, from the link's own
//     ?scope= or the live scope at that moment). Switching the live workspace never touches it.
//   - its OWN navigation: ctx.navigate(), a click on an <a href="#/…"> inside the tab, ctx.setScope()
//     and a scope-chip pick re-route THIS tab (re-render in place, tab hash + title updated) and never
//     location.hash — so the live tab stays where it was.
//   - its OWN view of the kit: while it mounts, renders or handles an event, ui/tabRoute.js points
//     hashQuery() / workScope() / pageScope() / currentScope() / navigateHash() at this tab's route, so
//     views that read "the address" get the tab's. ctx.state answers workspace/project from the tab's
//     scope, ctx.getScope() with the tab's scope.
//
// Dependency-injected (routes, state, …) so it is unit-testable without app.js.
//
// deps: {
//   routes,                         app.js route table [{ re, view, bare? }]
//   state,                          app.js global state (workspace/project are overlaid per tab)
//   ctxExtras,                      extra ctx members shared with the live ctx
//   openTab(hash, title, scope),    app.js openInTab
//   leave(hash),                    a route a tab cannot hold (bare/unknown): navigate the app there
//   openScopePickerFor(route, anchor)  the picker, scoped to the tab (app.js builds it)
//   renderError(e) -> node          the error card for a failed render
//   titleFor(strippedHash, crumbSlot) -> string   the tab label after the tab navigates
//   crumbTitle(crumbSlot) -> string|null          the breadcrumb's current label
// }

import { scopeFromHash, stripScope, withScopeInHash, scopeWorkspace } from './ui/scope.js';
import { enter } from './ui/tabRoute.js';

// The events whose handlers should see this tab's route; the capture listener opens the window and a
// timer closes it (dispatch is synchronous, so every handler of the event is inside it).
const EVENT_TYPES = ['click', 'dblclick', 'mousedown', 'pointerdown', 'keydown', 'keyup', 'input', 'change', 'submit', 'focusin', 'contextmenu'];

// A link target stamped with a scope: its own ?scope= wins, else `scope`; no scope known: unchanged.
export function pinHash(hash, scope) {
  const s = scopeFromHash(hash) ?? scope ?? null;
  return s ? withScopeInHash(hash, s) : hash;
}

// state with workspace/project answered from `scope` (writes go to the real state).
function stateFor(state, getScope) {
  return new Proxy(state, {
    get(target, prop) {
      if (prop === 'workspace' || prop === 'project') {
        const s = getScope();
        const ws = scopeWorkspace(s);
        if (prop === 'workspace') return ws ?? target.workspace;
        if (s?.kind !== 'repo') return null;
        const keep = target.project && target.project.wsSlug === s.ws && target.project.repoKey === s.repo;
        return keep ? target.project : { id: null, repoKey: s.repo, label: s.repo, wsSlug: s.ws };
      }
      return target[prop];
    },
    set(target, prop, value) { target[prop] = value; return true; },
  });
}

export function createPinnedMounter(deps) {
  // mount(scopedHash, node, { crumbSlot, actionsSlot, setHash }, retitle) -> Promise<close>
  return async function mountPinned(scopedHash, node, slots, retitle) {
    const { routes } = deps;
    const matchOf = (hash) => routes.find((r) => r.re.test(stripScope(hash)));
    let teardown = null;
    let seq = 0;
    let closed = false;

    const route = {
      hash: scopedHash,
      get scope() { return scopeFromHash(route.hash); },
      navigate(target) {
        const t = String(target ?? '');
        const full = pinHash(t, route.scope);
        const m = matchOf(full);
        if (!m || m.bare) { deps.leave(t); return Promise.resolve(); }
        route.hash = full;
        slots.setHash?.(full);
        return render({ retitleFromRoute: true });
      },
      replace(target) {
        const full = pinHash(String(target ?? ''), route.scope);
        route.hash = full;
        slots.setHash?.(full);
      },
      setScope(next) {
        return route.navigate(withScopeInHash(stripScope(route.hash), next));
      },
    };
    const getScope = () => route.scope;
    const tabState = stateFor(deps.state, getScope);

    node.__pinnedRoute = route;
    for (const type of EVENT_TYPES) {
      node.addEventListener(type, () => { const release = enter(route); setTimeout(release, 0); }, true);
    }
    // A plain click on an in-app link inside the tab goes to THIS tab. A view's own handler that already
    // dealt with the click (defaultPrevented), a modified click (ctrl/middle open another pinned tab —
    // app.js) and target=_blank links are left alone.
    node.addEventListener('click', (ev) => {
      if (ev.defaultPrevented || ev.button > 0 || ev.ctrlKey || ev.metaKey || ev.shiftKey || ev.altKey) return;
      const a = ev.target?.closest?.('a[href^="#/"]');
      if (!a || !node.contains(a) || a.getAttribute('target') === '_blank') return;
      ev.preventDefault();
      route.navigate(a.getAttribute('href'));
    });

    function ctxFor(m) {
      const hash = stripScope(route.hash);
      return {
        ...deps.ctxExtras,
        state: tabState,
        navigate: (h) => route.navigate(h),
        openTab: (h, t) => deps.openTab(h, t, route.scope),
        params: hash.match(m.re).slice(1),
        hash,
        refresh: () => render({}),
        crumbSlot: slots.crumbSlot, actionsSlot: slots.actionsSlot,
        getScope,
        setScope: (next) => route.setScope(next),
        openScopePicker: (anchor) => deps.openScopePickerFor(route, anchor),
      };
    }

    async function render({ retitleFromRoute = false } = {}) {
      const my = ++seq;
      const m = matchOf(route.hash);
      if (!m || m.bare) { deps.leave(stripScope(route.hash)); return; }
      const previous = teardown;
      teardown = null;
      if (previous) { try { previous(); } catch { /* already gone */ } }
      if (retitleFromRoute) {
        node.replaceChildren();
        slots.crumbSlot.replaceChildren();
        slots.actionsSlot.replaceChildren();
      }
      const release = enter(route);
      let td;
      try {
        td = await m.view.render(node, ctxFor(m));
      } catch (e) {
        node.replaceChildren(deps.renderError(e));
      } finally {
        release();
      }
      if (typeof td !== 'function') td = null;
      if (my !== seq || closed) { if (td) { try { td(); } catch { /* ignore */ } } return; }
      teardown = td;
      // Only refines the label when the view drew a breadcrumb; a tab that just navigated otherwise
      // takes the generic label of its new route (the old one would now be wrong).
      const refined = deps.crumbTitle(slots.crumbSlot);
      if (refined) retitle(refined);
      else if (retitleFromRoute) retitle(deps.titleFor(stripScope(route.hash), slots.crumbSlot));
    }

    await render();
    return () => {
      closed = true;
      seq += 1;
      const t = teardown;
      teardown = null;
      node.__pinnedRoute = null;
      t?.();
    };
  };
}
