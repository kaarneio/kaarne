// SPDX-License-Identifier: AGPL-3.0-or-later
// web/ui/page.js — pageHeader(), toolbar(), section(), panelPage().
//
// panelPage() is the one skeleton of the list and detail pages
// (Overview, Plans, Plan, Questions, Wiki, Search, Settings, Inbox):
// a page header, a sticky row with one toolbar button per
// panel, then a flow panel host. It is NOT for the session view: the session
// page (web/views/sessionView.js) keeps its own host and its dock (composer at
// the bottom, panel buttons beside it) — the composer is not
// put inside the Transcript panel. Nothing moves
// sessionView.js onto panelPage.
//
// pageHeader() is what finally writes ctx.actionsSlot: app.js's route()
// (and tabs.js's own per-tab copy) has created and threaded an actionsSlot
// node through every ctx alongside crumbSlot, but no
// view has ever populated it — style.css's `.content-bar-actions:empty {
// display: none; }` is the only reason that's gone unnoticed, the slot just
// silently collapses to nothing. crumbSlot is already in wide use
// (browse.js, search.js, workPlans.js, a dozen others all call
// `replace(ctx.crumbSlot, breadcrumb([...]))` directly); pageHeader() gives
// actionsSlot the equivalent one-call idiom instead of a view reaching into
// ctx.actionsSlot by hand.
//
// Kit-only: imports only dom.js's el/replace/breadcrumb and
// ui/scopeChip.js, nothing from a view. Takes `ctx` itself (not just its two
// slots) so a future kit component can grow the same "reads ctx, writes its
// slots" shape without a signature change here.

import { el, replace, breadcrumb } from '../dom.js';
import { scopeChipForRoute } from './scopeChip.js';
import { createPanelLayout } from './panelLayout.js';
import { panelHost } from './panels.js';

// pageHeader(ctx, {crumbs, title, sub, actions}) — crumbs/actions are
// each optional; a page with nothing to put in one slot just omits it
// (replace() is only called for a slot this actually has content for, so an
// earlier view's breadcrumb/actions from a stale ctx never lingers —
// though in practice ctx is always fresh per render). The scope chip is
// not an option: every header draws the one chip from ui/scopeChip.js,
// derived from the route (ctx.hash) and the scope (ctx.state / ui/scope.js) —
// 'Instance', 'All workspaces', the workspace or 'ws / repo' — so a view cannot draw
// its own. The chip is the button that calls ctx.openScopePicker(chip) (the scope picker).
export function pageHeader(ctx, { crumbs = null, title, sub = null, actions = [] } = {}) {
  if (crumbs && ctx?.crumbSlot) replace(ctx.crumbSlot, breadcrumb(crumbs));
  if (ctx?.actionsSlot) replace(ctx.actionsSlot, actions.length ? el('div', { class: 'actions' }, actions) : null);
  return el('div', { class: 'ui-page-header' },
    el('div', { class: 'page-title-row' },
      el('h1', { class: 'page-title' }, title),
      scopeChipForRoute(ctx)),
    sub ? el('p', { class: 'page-sub' }, sub) : null);
}

// toolbar(...children) — a horizontal action/filter strip: search.js's own
// `.tabs-with-controls` (tabs + a trailing sort <select>) and workPlans.js's
// identical shape, generalized past "must contain tabs."
export function toolbar(...children) {
  return el('div', { class: 'ui-toolbar' }, children);
}

// section(title, ...children) — a plain titled block, one notch below a
// full .card: workPlans.js's activity strip and stat-tile groupings each
// hand-roll their own bare `el('h2', {}, title)` + wrapper div today.
export function section(title, ...children) {
  return el('section', { class: 'ui-section' },
    title ? el('h2', {}, title) : null,
    children);
}

// --- headedPanel -----------------------------------------------------------------

// headedPanel({ title, summary?, actions?, body, box?, expanded?, storageKey?, className? })
//   -> { element, setSummary, expand, collapse, toggle, isExpanded, destroy }
//
// ONE titled thing inside a page (a "Linked here" list, a symbol tile, a trail, a version of a file)
// drawn the way the plan page draws its panels: the header ABOVE (chevron + title, then the summary and the actions) and the
// body in its own box under it. It is the kit's own panelHost with a single panel, not a second implementation: the header is
// panelHost's .panel-header, so the chevron button is the only collapse toggle and Enter, Space and a click all work on it.
//   title     text or a node (the panel's title).
//   summary   text or a node, shown in the header after the title (a count, chips, a caption).
//   actions   nodes drawn at the end of the header (a Close button, a drill-in link).
//   body      a node, or a function returning one; it is built when the panel is first expanded and kept after that.
//   box       true (default) = the body sits in one card (the L2 surface); false = the body is drawn as it is (a canvas that
//             is its own frame).
//   expanded  the first state (default true); storageKey keeps it per browser (default: not kept).
// The element is the <section.panel>, taken out of its one-panel host, so a page's own grid never sees a host in the way.
export function headedPanel({ title, summary = null, actions = null, body = null, box = true, expanded = true, storageKey = null, className = '' } = {}) {
  const id = 'box';
  const layout = createPanelLayout({ storageKey, panels: [{ id, defaultState: expanded === false ? 'collapsed' : 'expanded' }] });
  const mount = (slot) => {
    const content = typeof body === 'function' ? body() : body;
    slot.append(box ? el('div', { class: 'card ui-headed-box' }, content) : content);
    return null;
  };
  const host = panelHost(layout, [{ id, title, noHide: true, keepMounted: true, actions: actions ?? undefined, mount }], { flow: true });
  const element = host.element.querySelector('section');
  element.classList.add('panel-sub');
  element.removeAttribute('data-panel-id'); // not a page panel: a page's own lookups of [data-panel-id] must never see it
  if (className) for (const c of className.split(/\s+/).filter(Boolean)) element.classList.add(c);
  if (summary != null && summary !== '') host.setSummary(id, summary);
  return {
    element,
    setSummary: (content) => host.setSummary(id, content),
    expand: () => layout.set(id, 'expanded'),
    collapse: () => layout.set(id, 'collapsed'),
    toggle: () => layout.toggleCollapsed(id),
    isExpanded: () => layout.get(id) === 'expanded',
    destroy: () => host.destroy(),
  };
}

// --- panelPage ------------------------------------------------------------------

// Below this width of the PAGE ELEMENT (not the viewport: the right rail changes
// the page's width without changing the window's) the page is one column, its
// toolbar shows glyphs only and the layout turns accordion on.
export const PAGE_NARROW_BELOW_PX = 820;

// The WINDOW width from which a page that asks for it (columns.from) draws its two stacks (the single-plan page).
// The window's, not the page element's: it is the design's own rule, `@media (min-width: 1900px)`, so a 1920 px window is two
// columns although the sidebar leaves its page about 1570 px.
export const PAGE_WIDE_FROM_PX = 1900;

// The least width of the PAGE ELEMENT at which such a page still draws its two stacks (columns.minWidth). The design has no right rail;
// here the rail can be dragged open in a wide window and leave the page far narrower than the window says (a 1920 px window with the rail
// at 700 px: a 915 px page, whose right stack would be 383 px — a History line no longer fits). At 1200 px the right stack keeps 500 px.
export const PAGE_STACKS_MIN_PX = 1200;

// The classes panelPage({ v2: true }) puts on its root; a view
// that is not on panelPage puts the same string on its own root.
export const CARDS_V2_CLASSES = 'cards-v2 cards-v3';

// panelPage({ ctx?, key, header?, panels, defaults?, columns?, narrowBelow? })
//   -> { element, host, layout, setBadge, setSummary, destroy }
//
//  ctx       the view's ctx; pageHeader() writes its crumb and actions slots.
//  key       the page's name. The layout lives under
//            'kaarne.page.<key>.layout.v1' — one per page per browser.
//            The helper never calls layout.set itself:
//            defaults go into the layout as defaults, so a stored
//            layout wins, and a resize only changes the accordion flag.
//  header    { crumbs, title, sub, actions } as pageHeader().
//  panels    [def…] as panelHost() (id, title, icon, mount, noHide, actions…).
//  defaults  { <id>: 'expanded'|'collapsed'|'hidden' }, for ids with no stored
//            state; an id not named is expanded.
//  columns   { detail: [id…], top?: [id…], from?: px, minWidth?: px, span?: true } — an optional
//            two-stack arrangement (list | detail, as Wiki and Inbox): the ids named in `detail` go
//            to the right stack, every other panel to the left one. Below the narrow
//            width it is one column (the left stack, then the right).
//            The keys after `detail` are opt-in; a page that
//            passes none of them is built exactly as before:
//              top   panels that belong to neither stack: they stay directly in the host,
//                    ahead of the stacks (a full-width row above the columns).
//              from  the WINDOW width (px) at which the two stacks start: the media query
//                    `(min-width: <from>px)`, asked through matchMedia and followed while the
//                    page lives — not the page element's width, which is what `narrowBelow`
//                    reads (default: no such rule, the stacks start at the narrow width).
//                    Under it the page is one column although it is not "narrow" (no
//                    accordion, no glyph-only toolbar): only data-columns changes. A narrow
//                    page is one column whatever the window; with no matchMedia, one column.
//              minWidth  read only with `from`: the least width of the PAGE ELEMENT (px) the two
//                    stacks need. A wide window whose page is narrower than this (the right rail
//                    is open) is one column, still not "narrow". Default: no such floor.
//              span  true = the span rule: when every panel of one stack is closed (collapsed
//                    or hidden) the host gets data-span="list" (the left stack is the open
//                    one) or "detail" (the right one is) so the style sheet lets the open
//                    stack take the full width; when both stacks have an open panel, or both
//                    are closed, there is no data-span. The layout is read, never written.
//  narrowBelow  the page width (px) under which the page is narrow; default
//            PAGE_NARROW_BELOW_PX. A page whose two stacks read well on a
//            narrower page (the landing) asks for less.
//  v2        true = the page opts into the content card system
//            (style.css block V2-BASE): the root gets the classes cards-v2 AND
//            cards-v3 (the v3 rules are a delta on the v2 base and are only ever
//            used together). Default false: a page that does not ask renders
//            exactly as before. The classes go on this page root only, never on
//            html / body / the shell (the chrome is out of reach).
//
// element.dataset.columns is '2' or '1', and the class ui-panel-page-narrow is
// on while the page is narrow. destroy() disconnects the observer and tears the
// host down: views return it from render() (the router's teardown contract).
export function panelPage({ ctx = null, key, header = null, panels = [], defaults = {}, columns = null, narrowBelow = PAGE_NARROW_BELOW_PX, v2 = false } = {}) {
  if (typeof key !== 'string' || !key) throw new Error('panelPage: key is required');
  const layout = createPanelLayout({
    storageKey: `kaarne.page.${key}.layout.v1`,
    panels: panels.map((def) => ({ id: def.id, defaultState: defaults?.[def.id] })),
  });
  const host = panelHost(layout, panels, { flow: true });
  const twoColumns = Boolean(columns && Array.isArray(columns.detail) && columns.detail.length);
  const columnsFrom = twoColumns && Number.isFinite(columns.from) && columns.from > 0 ? columns.from : null; // opt-in: under it, one column
  // The window's own answer to `(min-width: <from>px)` — the same width a style sheet's @media reads. Asked only by a page that passes `from`.
  const wideQuery = columnsFrom != null && typeof globalThis.matchMedia === 'function' ? globalThis.matchMedia(`(min-width: ${columnsFrom}px)`) : null;
  const windowWideEnough = () => columnsFrom == null || wideQuery?.matches === true;
  const stacksMinWidth = columnsFrom != null && Number.isFinite(columns.minWidth) && columns.minWidth > 0 ? columns.minWidth : null; // opt-in, with `from` only
  const topIds = twoColumns && Array.isArray(columns.top) ? columns.top : []; // opt-in: full-width panels above the stacks
  const spanOn = twoColumns && columns.span === true; // opt-in: the span rule
  let unsubscribeSpan = null;

  if (twoColumns) {
    // One host, so one toolbar and one layout; its panels are moved into two
    // stacks (the host only ever detaches a panel on removePanel, and the page
    // does not expose that).
    const left = el('div', { class: 'ui-panel-page-stack ui-panel-page-stack-list' });
    const right = el('div', { class: 'ui-panel-page-stack ui-panel-page-stack-detail' });
    const tops = [];
    const listIds = [];
    const detailIds = [];
    // The host's own panels only: a body that is already mounted may hold a headedPanel's <section> of its own (CARD-HEADERS).
    for (const section of [...host.element.childNodes].filter((n) => n.tagName === 'SECTION')) {
      const id = section.getAttribute('data-panel-id');
      if (topIds.includes(id)) { tops.push(section); continue; }
      if (columns.detail.includes(id)) { right.append(section); detailIds.push(id); } else { left.append(section); listIds.push(id); }
    }
    host.element.prepend(left, right);
    if (tops.length) host.element.prepend(...tops);
    host.element.classList.add('ui-panel-page-cols');
    if (spanOn) {
      const noneOpen = (ids) => ids.every((id) => layout.get(id) !== 'expanded');
      const updateSpan = () => {
        const l = noneOpen(listIds);
        const r = noneOpen(detailIds);
        if (l === r) delete host.element.dataset.span;
        else host.element.dataset.span = l ? 'detail' : 'list';
      };
      unsubscribeSpan = layout.subscribe(updateSpan);
      updateSpan();
    }
  }

  // A noHide panel has no toolbar button: a page whose panels are all noHide (Sessions,
  // Journals: one panel, always drawn) has nothing to put in the strip, so the strip is
  // marked empty and style.css (PAGE-TEMPLATE) draws no line, rule or gap for it. The node
  // stays (the page's children are the same on every page).
  const barEmpty = !panels.some((def) => !def?.noHide);
  const bar = el('div', { class: barEmpty ? 'ui-panel-page-bar ui-panel-page-bar-empty' : 'ui-panel-page-bar' }, host.toolbar({ orientation: 'horizontal' }));
  if (barEmpty) bar.hidden = true;
  const element = el('div', { class: v2 === true ? `ui-panel-page ${CARDS_V2_CLASSES}` : 'ui-panel-page', dataset: { columns: twoColumns && windowWideEnough() ? '2' : '1' } },
    header ? pageHeader(ctx, header) : null,
    bar,
    host.element);

  // The page element's own width comes from the observer (narrow, roomy); the window's is windowWideEnough(). Before the first measurement
  // the page is taken to be neither narrow nor short of room.
  let narrow = false;
  let roomy = true;
  const applyColumns = () => { element.dataset.columns = twoColumns && !narrow && roomy && windowWideEnough() ? '2' : '1'; };
  function applyWidth(width) {
    narrow = width < narrowBelow;
    roomy = stacksMinWidth == null || width >= stacksMinWidth;
    layout.setAccordion(narrow);
    element.classList.toggle('ui-panel-page-narrow', narrow);
    applyColumns();
  }
  wideQuery?.addEventListener('change', applyColumns);

  let observer = null;
  if (typeof ResizeObserver !== 'undefined') {
    observer = new ResizeObserver((entries) => {
      const w = entries[entries.length - 1]?.contentRect?.width;
      if (typeof w === 'number' && w > 0) applyWidth(w);
    });
    observer.observe(element);
  }

  return {
    element, host, layout,
    setBadge: (id, b) => host.setBadge(id, b),
    setSummary: (id, content) => host.setSummary(id, content),
    destroy() {
      observer?.disconnect();
      observer = null;
      wideQuery?.removeEventListener('change', applyColumns);
      unsubscribeSpan?.();
      unsubscribeSpan = null;
      host.destroy();
      element.remove();
    },
  };
}
