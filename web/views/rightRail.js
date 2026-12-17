// SPDX-License-Identifier: AGPL-3.0-or-later
// ONE shared right-rail chrome owning
// its own width/resize/collapse/persistence, with every surface registered
// into it as a tenant rather than each building its own panel.
//
// The tenants (Ask AI, Notifications,
// Inbox, Search, ...) are kit PANELS now, no longer accordion sections:
//   - createPanelLayout({ storageKey: 'kaarne.rail.layout.v1' }) holds which
//     panel is expanded / collapsed / hidden and how the expanded ones share
//     the height; the registered tenants are its dynamic set (registerTenant
//     = layout.ensure + host.addPanel, unregisterTenant = host.removePanel +
//     layout.forget). Several panels can be open at once; below 600 px of host
//     height the kit's own accordion rule applies (panels.js).
//   - the rail's edge strip is the collapse button plus the kit's vertical
//     toolbar (host.toolbar). A collapsed rail is the strip only; a click on a
//     strip button while it is collapsed expands the rail and sets that panel
//     expanded (what the old icon strip did). With the rail open the strip is
//     the kit's own show/hide toggle (Alt+click = solo).
//   - a panel's content mounts only while its panel is expanded and unmounts on
//     collapse and on hide (the same "an idle tenant costs nothing" rule).
//   - a panel's collapsed summary line is the tenant's optional summary();
//     without it the header shows the label (and the badge) only.
//   - there is no pin any more: a panel stays as the user left it. togglePin is
//     still returned, as a no-op (the return line is matched as text by
//     searchTenant.test.mjs).
//
// autoExpand ("a rail panel may still open by itself
// when a message arrives, as today") is the ONE place where a panel changes
// state without the user. It expands a COLLAPSED panel only: never a hidden one
// (the user put it away), never un-collapses the rail (the strip badge carries
// the news there) and never while focus is inside another open panel (it must not
// yank what the user is typing in). Everything else is the user's own action.
//
// CSP note: no el(..., {style: '...'}) here —
// this app's CSP (style-src 'self') blocks whole-string inline styles, so
// all layout lives in style.css's .right-rail-* rules (the RIGHT-RAIL block).
// Per-property writes (root.style.width = ...) are CSP-safe and stay where used.

import { el } from '../dom.js';
import { createPanelLayout } from '../ui/panelLayout.js';
import { panelHost } from '../ui/panels.js';
import { bindEdgeHandle } from '../ui/edgeHandle.js';
import { readKey, writeKey } from '../ui/prefs.js';

const COLLAPSED_KEY = 'kaarne-rail-collapsed';
const WIDTH_KEY = 'kaarne-rail-width';
const LAYOUT_KEY = 'kaarne.rail.layout.v1';
const WIDTH_MIN = 280;
const WIDTH_DEFAULT = 360;
// The maximum is no longer a fixed
// 640 — it follows the viewport, but the content column always keeps at
// least CONTENT_MIN px and the rail never takes more than 70% of the window.
const CONTENT_MIN = 480;
const MAX_VIEWPORT_FRACTION = 0.7;
const WIDE_VIEWPORT_FRACTION = 0.5;
const KEY_STEP = 24;
const SIDEBAR_DEFAULT = 220; // style.css :root --sidebar-width
const SIDEBAR_COLLAPSED = 44; // style.css html[data-sidebar="collapsed"] .sidebar

// Pure (exported for the node tests): the widest the rail may be in a
// `viewport`-px-wide window with a `sidebar`-px sidebar. Never below WIDTH_MIN.
export function railMaxWidth(viewport, sidebar = SIDEBAR_DEFAULT) {
  const room = Math.min(viewport - sidebar - CONTENT_MIN, MAX_VIEWPORT_FRACTION * viewport);
  return Math.max(WIDTH_MIN, Math.floor(room));
}

// Pure: `width` clamped into [WIDTH_MIN, railMaxWidth(...)].
export function clampRailWidth(width, viewport, sidebar = SIDEBAR_DEFAULT) {
  return Math.min(railMaxWidth(viewport, sidebar), Math.max(WIDTH_MIN, Math.round(width)));
}

// Pure: the double-click "wide" preset — half the viewport, clamped.
export function railWidePreset(viewport, sidebar = SIDEBAR_DEFAULT) {
  return clampRailWidth(WIDE_VIEWPORT_FRACTION * viewport, viewport, sidebar);
}

function viewportWidth() {
  return typeof window !== 'undefined' && window.innerWidth > 0 ? window.innerWidth : 1280;
}
function sidebarWidth() {
  const root = typeof document !== 'undefined' ? document.documentElement : null;
  if (!root) return SIDEBAR_DEFAULT;
  if (root.dataset?.sidebar === 'collapsed') return SIDEBAR_COLLAPSED;
  const px = typeof getComputedStyle === 'function'
    ? parseInt(getComputedStyle(root).getPropertyValue('--sidebar-width'), 10) : NaN;
  return px > 0 ? px : SIDEBAR_DEFAULT;
}
function maxWidth() { return railMaxWidth(viewportWidth(), sidebarWidth()); }
function clampWidth(w) { return clampRailWidth(w, viewportWidth(), sidebarWidth()); }
// Collapsed default: same reasoning as orchestratorBar.js's own
// isCollapsed() — brand-new chrome landing on every page at once starts
// minimized to a slim badge strip; a tenant with something to say is
// still visible via its badge, never hidden by the collapse.
function isCollapsed() { return readKey(COLLAPSED_KEY) !== '0'; }
function setCollapsed(v) { writeKey(COLLAPSED_KEY, v ? '1' : '0'); }
// A stored width is clamped to the CURRENT maximum (not rewritten): a rail
// saved at 640 on a wide monitor shrinks on a narrow window and comes back
// when the window grows again.
function getWidth() {
  const saved = Number(readKey(WIDTH_KEY));
  return clampWidth(saved >= WIDTH_MIN ? saved : WIDTH_DEFAULT);
}
function setWidth(w) { writeKey(WIDTH_KEY, String(w)); }

// tenant: { id, label, icon? (an el()-built node), summary()? (a short text for
// the collapsed header), fit? (true: an expanded panel is as tall as its content,
// up to its share of the rail; panels.js), mount(container) -> optional { unmount() }
// cleanup called when its panel collapses or hides, or the rail itself is destroyed }.
// Tenants are drawn in the order given (mountRightRail's tenants, then registerTenant
// in call order): quickChatTenant.init puts its `lead` tenants before Ask AI.
// Badge counts are a live update via updateBadge(id, count) — a tenant's unread
// count changes from data the rail never fetches itself.
export function mountRightRail(container, tenants = []) {
  const registry = new Map(); // id -> tenant
  const badgeCounts = new Map();

  const hadLayout = readKey(LAYOUT_KEY) != null;

  // First run (nothing saved at all): the first tenant starts expanded, the rest
  // collapsed — the default the accordion had. A tenant the layout has never seen
  // (a later release adds one) starts collapsed, which is also what lets
  // autoExpand open it.
  function defaultStateFor(id) {
    if (!hadLayout && registry.size === 1) return 'expanded';
    return 'collapsed';
  }

  const layout = createPanelLayout({ storageKey: LAYOUT_KEY });
  // A click on a strip button while the rail is collapsed opens the rail on that
  // panel: the kit's toolbar calls toggleShown / solo, so these two are answered
  // here and everything else is the layout's own.
  const hostLayout = {
    ...layout,
    toggleShown(id) {
      if (isCollapsed()) { activate(id); return; }
      layout.toggleShown(id);
    },
    solo(id) {
      if (isCollapsed()) { setCollapsed(false); applyLayout(); }
      layout.solo(id);
    },
  };
  const host = panelHost(hostLayout, []);
  host.element.classList.add('right-rail-host');
  const toolbarNode = host.toolbar({ orientation: 'vertical' });

  const collapseBtn = el('button', {
    class: 'right-rail-collapse-btn', type: 'button', 'aria-label': 'Collapse or expand the rail',
    'aria-expanded': isCollapsed() ? 'false' : 'true',
  }, isCollapsed() ? '‹' : '›');
  const strip = el('div', { class: 'right-rail-strip' }, collapseBtn, toolbarNode);
  const resizeHandle = el('div', {
    class: 'right-rail-resize-handle edge-handle', role: 'separator', 'aria-orientation': 'vertical',
    'aria-label': 'Resize the right rail', tabindex: '0',
    title: 'Drag, or use the arrow keys, to resize — double-click for a wide rail',
  });
  const root = el('div', { class: 'right-rail-root' }, resizeHandle, strip, host.element);
  container.append(root);
  // Nothing is drawn at rest; near the pointer, on focus and while dragged.
  const unbindEdge = bindEdgeHandle(resizeHandle, { axis: 'x' });

  function applyLayout() {
    const collapsed = isCollapsed();
    root.style.width = collapsed ? '48px' : getWidth() + 'px';
    root.classList.toggle('right-rail-collapsed', collapsed);
    collapseBtn.textContent = collapsed ? '‹' : '›';
    collapseBtn.setAttribute('aria-expanded', collapsed ? 'false' : 'true');
    syncHandleAria(collapsed);
  }

  function syncHandleAria(collapsed = isCollapsed()) {
    resizeHandle.setAttribute('tabindex', collapsed ? '-1' : '0');
    resizeHandle.setAttribute('aria-valuemin', String(WIDTH_MIN));
    resizeHandle.setAttribute('aria-valuemax', String(maxWidth()));
    resizeHandle.setAttribute('aria-valuenow', String(collapsed ? 48 : getWidth()));
  }

  function paintBadge(id) {
    const count = badgeCounts.get(id);
    host.setBadge(id, count ? { tone: 'info', count } : null);
  }

  function paintSummary(id) {
    const tenant = registry.get(id);
    if (!tenant || typeof tenant.summary !== 'function') return;
    let text = null;
    try { text = tenant.summary(); } catch { /* a tenant's bug must not wedge the rail */ }
    host.setSummary(id, text);
  }

  function panelDef(tenant) {
    return {
      id: tenant.id,
      title: tenant.label,
      icon: tenant.icon ?? undefined,
      keepMounted: false,
      summaryCollapsedOnly: true,
      fit: tenant.fit === true,
      mount(body) {
        const result = tenant.mount(body);
        return result && typeof result.unmount === 'function' ? { unmount: () => result.unmount() } : {};
      },
    };
  }

  // The user's own open (a strip button on a collapsed rail, or a tenant acting on
  // a user action — e.g. Ask AI's spawn, a search from the top bar): expands the
  // rail if it is collapsed and expands this panel (a hidden one comes back).
  function activate(id) {
    if (!registry.has(id)) return;
    if (isCollapsed()) { setCollapsed(false); applyLayout(); }
    layout.set(id, 'expanded');
  }

  // Something new arrived for `id` (a tenant's own poll decided so) — see the
  // module comment: the one place a panel changes state by itself.
  // Returns whether the panel is expanded afterwards.
  function autoExpand(id) {
    if (!registry.has(id)) return false;
    const state = layout.get(id);
    if (state === 'expanded') return true;
    if (state !== 'collapsed') return false; // hidden: the user put it away
    const active = typeof document !== 'undefined' ? document.activeElement : null;
    if (active && active !== document.body) {
      for (const section of host.element.querySelectorAll('section')) {
        const otherId = section.getAttribute('data-panel-id');
        if (otherId === id || layout.get(otherId) !== 'expanded') continue;
        if (section.contains(active)) return false;
      }
    }
    layout.set(id, 'expanded');
    return true;
  }

  // The pin is gone (a panel stays as the user left it); kept so the returned
  // object — matched as text by searchTenant.test.mjs — does not change.
  function togglePin() {}

  function registerTenant(tenant) {
    if (registry.has(tenant.id)) unregisterTenant(tenant.id);
    registry.set(tenant.id, tenant);
    layout.ensure(tenant.id, { defaultState: defaultStateFor(tenant.id) });
    host.addPanel(panelDef(tenant));
    paintBadge(tenant.id);
    paintSummary(tenant.id);
  }

  function unregisterTenant(id) {
    if (!registry.has(id)) return;
    host.removePanel(id); // unmounts it
    layout.forget(id);
    registry.delete(id);
    badgeCounts.delete(id);
  }

  function updateBadge(id, count) {
    badgeCounts.set(id, count);
    paintBadge(id);
    paintSummary(id);
  }

  function isOpen(id) { return layout.get(id) === 'expanded'; }

  // The summaries follow the layout (a panel that just collapsed shows its line).
  const unsubscribeSummaries = layout.subscribe(() => { for (const id of registry.keys()) paintSummary(id); });

  collapseBtn.addEventListener('click', () => { setCollapsed(!isCollapsed()); applyLayout(); });

  // Same pointerdown/move/up + clamp-and-persist-on-release pattern
  // orchestratorBar.js's own bindResize uses for its height drag — here
  // it's a left-edge handle growing the rail as the pointer moves LEFT.
  // (.is-dragging keeps the edge handle drawn while it is dragged.)
  let dragging = false;
  let startX = 0;
  let startWidth = WIDTH_DEFAULT;
  let dragWidth = WIDTH_DEFAULT;
  resizeHandle.addEventListener('pointerdown', (e) => {
    if (isCollapsed()) return;
    dragging = true;
    resizeHandle.classList.add('is-dragging');
    startX = e.clientX;
    startWidth = root.getBoundingClientRect().width;
    dragWidth = startWidth;
    resizeHandle.setPointerCapture(e.pointerId);
  });
  resizeHandle.addEventListener('pointermove', (e) => {
    if (!dragging) return;
    dragWidth = clampWidth(startWidth + (startX - e.clientX));
    root.style.width = dragWidth + 'px';
  });
  const endDrag = () => {
    if (!dragging) return;
    dragging = false;
    resizeHandle.classList.remove('is-dragging');
    setWidth(clampWidth(dragWidth));
    syncHandleAria();
  };
  resizeHandle.addEventListener('pointerup', endDrag);
  resizeHandle.addEventListener('pointercancel', endDrag);

  // Sets, persists and paints a width (already clamped by the caller or not —
  // it is clamped again here).
  function commitWidth(w) {
    setWidth(clampWidth(w));
    applyLayout();
  }

  // Keyboard resize (no takeover, no detach): ArrowLeft moves the left edge
  // left = wider, ArrowRight narrower, by KEY_STEP; Home = widest, End = narrowest.
  resizeHandle.addEventListener('keydown', (e) => {
    if (isCollapsed()) return;
    const current = getWidth();
    let next = null;
    if (e.key === 'ArrowLeft') next = current + KEY_STEP;
    else if (e.key === 'ArrowRight') next = current - KEY_STEP;
    else if (e.key === 'Home') next = maxWidth();
    else if (e.key === 'End') next = WIDTH_MIN;
    if (next === null) return;
    e.preventDefault();
    commitWidth(next);
  });

  // Double-click toggles between the width the user had and the wide preset
  // (half the viewport, clamped). The width to go back to lives in memory;
  // after a reload while wide, going back lands on the default.
  let restoreWidth = null;
  resizeHandle.addEventListener('dblclick', () => {
    if (isCollapsed()) return;
    const current = getWidth();
    const wide = railWidePreset(viewportWidth(), sidebarWidth());
    if (current === wide) {
      const back = restoreWidth ?? WIDTH_DEFAULT;
      restoreWidth = null;
      commitWidth(back);
    } else {
      restoreWidth = current;
      commitWidth(wide);
    }
  });

  // A shrinking window pulls the rail in under the new maximum.
  const onWindowResize = () => applyLayout();
  if (typeof window !== 'undefined') window.addEventListener('resize', onWindowResize);

  applyLayout();
  tenants.forEach(registerTenant);

  function destroy() {
    unsubscribeSummaries();
    unbindEdge();
    host.destroy(); // unmounts every open tenant
    if (typeof window !== 'undefined') window.removeEventListener('resize', onWindowResize);
    root.remove();
  }

  return { registerTenant, unregisterTenant, updateBadge, activate, autoExpand, togglePin, isOpen, destroy };
}
