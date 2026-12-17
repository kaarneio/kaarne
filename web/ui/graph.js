// SPDX-License-Identifier: AGPL-3.0-or-later
// web/ui/graph.js — the generic graph primitives,
// extracted from web/views/sessionGraph.js with no behaviour change. The
// child-agent mini-graph and the provenance map need the same pieces,
// so they live in the kit; the session-specific parts (edge colour/dash read
// off a session/turn/question node, the card builders, expansion state) stay
// in sessionGraph.js.
//
// The shape is the one sessionGraph.js documents at length: DOM node cards
// over an SVG edge layer, both children of one `.sg-world` element that
// pan/zoom moves with a single CSS transform. Positions come from MEASURED
// card sizes (layoutLayers reads each node's el.offsetWidth/offsetHeight), so
// the caller measures after the cards are in the document and re-runs the
// layout on a later size change (a ResizeObserver, as sessionGraph.js does).
//
// Exports: bezierPath, layoutLayers, bindPanZoom, graphCanvas, regionLayer.
// regionLayer (graph × releases) is the optional band layer UNDER the edges.
// The CSS (.sg-viewport/.sg-world/.sg-edges/.sg-cards/.sg-edge/.sg-node) stays
// in style.css under its existing sg-* names.

import { el } from '../dom.js';

const SVG_NS = 'http://www.w3.org/2000/svg';

// Defaults match the values sessionGraph.js has always passed.
const DEFAULT_GAPS = { columnGap: 56, rowGap: 14, rootGap: 30 };

// Cubic bezier from (x1,y1) to (x2,y2), control points at the horizontal
// midpoint — a left-to-right edge that leaves and enters horizontally.
export function bezierPath(x1, y1, x2, y2) {
  const mx = x1 + (x2 - x1) / 2;
  return `M ${x1} ${y1} C ${mx} ${y1}, ${mx} ${y2}, ${x2} ${y2}`;
}

// Layered left-to-right layout. `nodesById` is a Map of id -> node where each
// node is { column, children: id[], el? } and the children's column index
// picks the lane; `rootIds` are placed as separate vertical bands. Writes
// n.x / n.y on every node (reads n.el.offsetWidth/offsetHeight) and returns
// { width, height } of the whole drawing.
//
// Deliberately top-aligned rather than vertically centered against children:
// a parent stacks flush with its first child's band. Simple, deterministic,
// and legible at any depth.
//
// Optional `xOffset` (added to every x) and `yStart` (the first root's top; the
// returned height is then the absolute bottom of the last root) let a caller
// place SUBSETS of the roots band by band — column widths are always measured
// over the whole `nodesById`, so every band shares the same columns. Both
// default to 0, which is the layout this function has always produced.
export function layoutLayers(nodesById, rootIds, { columnGap, rowGap, rootGap, xOffset, yStart } = {}) {
  const X_OFFSET = xOffset ?? 0;
  const COLUMN_GAP = columnGap ?? DEFAULT_GAPS.columnGap;
  const ROW_GAP = rowGap ?? DEFAULT_GAPS.rowGap;
  const ROOT_GAP = rootGap ?? DEFAULT_GAPS.rootGap;

  // Column count is derived from the nodes themselves, not a fixed number.
  let maxColumn = 0;
  for (const n of nodesById.values()) maxColumn = Math.max(maxColumn, n.column);
  const numColumns = maxColumn + 1;
  const colWidth = new Array(numColumns).fill(0);
  for (const n of nodesById.values()) colWidth[n.column] = Math.max(colWidth[n.column], n.el?.offsetWidth || 0);
  const colX = new Array(numColumns).fill(0);
  for (let c = 1; c < numColumns; c++) colX[c] = colX[c - 1] + colWidth[c - 1] + COLUMN_GAP;

  const heightCache = new Map();
  function heightOf(id) {
    if (heightCache.has(id)) return heightCache.get(id);
    const n = nodesById.get(id);
    let h = n.el?.offsetHeight || 0;
    if (n.children.length) {
      const stacked = n.children.reduce((sum, cid, i) => sum + heightOf(cid) + (i > 0 ? ROW_GAP : 0), 0);
      h = Math.max(h, stacked);
    }
    heightCache.set(id, h);
    return h;
  }

  function place(id, top) {
    const n = nodesById.get(id);
    n.x = colX[n.column] + X_OFFSET;
    n.y = top;
    let childTop = top;
    for (const cid of n.children) {
      place(cid, childTop);
      childTop += heightOf(cid) + ROW_GAP;
    }
  }

  let cursorY = yStart ?? 0;
  for (const rootId of rootIds) {
    place(rootId, cursorY);
    cursorY += heightOf(rootId) + ROOT_GAP;
  }

  return { width: colX[numColumns - 1] + colWidth[numColumns - 1] + X_OFFSET, height: Math.max(0, cursorY - ROOT_GAP) };
}

// A press that starts on one of these is the control's own (bindPanZoom neither captures it nor pans).
const CONTROL_SELECTOR = 'a, button, input, select, textarea';

// Pointer-drag pan, wheel + two-finger pinch zoom. Same technique family as
// web/atlas/renderer.js's WebGL camera (drag accumulates a translate, wheel
// zooms toward the cursor), adapted to a CSS transform on a shared DOM+SVG
// "world" layer instead of a GL camera matrix, since a graph's edges and
// cards need to move and scale together as plain DOM/SVG siblings.
// `min`/`max` bound the zoom; `activateSelector` names the cards whose
// `__onActivate` the capture-phase click recovery below invokes.
export function bindPanZoom(viewport, world, { min = 0.2, max = 3, activateSelector = '.sg-node[role="button"]' } = {}) {
  let panX = 0;
  let panY = 0;
  let zoom = 1;
  function apply() {
    world.style.transform = `translate(${panX}px, ${panY}px) scale(${zoom})`;
  }
  apply();

  function zoomAround(clientX, clientY, nextZoom) {
    const rect = viewport.getBoundingClientRect();
    const cx = clientX - rect.left;
    const cy = clientY - rect.top;
    const worldX = (cx - panX) / zoom;
    const worldY = (cy - panY) / zoom;
    // The manual range stays [min, max]. A zoom a Fit left below `min` is not jumped up to it by the next gesture: that
    // gesture may not go lower than where the view is, and once it is back in range `min` holds again.
    zoom = Math.min(max, Math.max(Math.min(min, zoom), nextZoom));
    panX = cx - worldX * zoom;
    panY = cy - worldY * zoom;
    apply();
  }

  const pointers = new Map(); // pointerId -> {x, y}
  let pinchStartDist = null;
  let pinchStartZoom = 1;

  viewport.addEventListener('pointerdown', (e) => {
    // A press that starts on a link, a button or a form control is the control's own: no capture and no pan. The capture
    // below re-targets the click that follows to the viewport itself (see the click recovery), and that click is then lost to the
    // link — a plain click on a card's title link went nowhere and a Ctrl-click opened no tab. Decision: skip the capture for
    // `a, button, input, select, textarea` (rather than capturing once the pointer passed a drag threshold: a capture taken
    // mid-gesture would re-target the click of a press that moved only a little, the same defect again). A drag that starts on
    // the text of a link does not pan; one that starts anywhere else on the card does.
    if (e.target?.closest?.(CONTROL_SELECTOR)) return;
    viewport.setPointerCapture(e.pointerId);
    pointers.set(e.pointerId, { x: e.clientX, y: e.clientY });
    if (pointers.size === 2) {
      const [a, b] = [...pointers.values()];
      pinchStartDist = Math.hypot(a.x - b.x, a.y - b.y);
      pinchStartZoom = zoom;
    }
    viewport.classList.add('sg-dragging');
  });
  viewport.addEventListener('pointermove', (e) => {
    if (!pointers.has(e.pointerId)) return;
    const prev = pointers.get(e.pointerId);
    pointers.set(e.pointerId, { x: e.clientX, y: e.clientY });
    if (pointers.size === 1) {
      panX += e.clientX - prev.x;
      panY += e.clientY - prev.y;
      apply();
    } else if (pointers.size === 2 && pinchStartDist != null) {
      const [a, b] = [...pointers.values()];
      const dist = Math.hypot(a.x - b.x, a.y - b.y);
      const mid = { x: (a.x + b.x) / 2, y: (a.y + b.y) / 2 };
      zoomAround(mid.x, mid.y, pinchStartZoom * (dist / pinchStartDist));
    }
  });
  function release(e) {
    pointers.delete(e.pointerId);
    pinchStartDist = null;
    if (pointers.size === 0) viewport.classList.remove('sg-dragging');
  }
  viewport.addEventListener('pointerup', release);
  viewport.addEventListener('pointercancel', release);
  viewport.addEventListener('pointerleave', (e) => { if (e.buttons === 0) release(e); });

  viewport.addEventListener('wheel', (e) => {
    e.preventDefault();
    zoomAround(e.clientX, e.clientY, zoom * Math.exp(-e.deltaY * 0.0015));
  }, { passive: false });

  // A drag that started ON a card would otherwise ALSO fire that card's own
  // click once the pointer lifts (the browser's native click still targets
  // wherever pointerdown/pointerup landed, drag distance notwithstanding) —
  // suppressed here at the capture phase, before it ever reaches a card's
  // own bubble-phase click listener, same CLICK_SLOP idea atlas.js's own
  // pointerup handler uses, just applied as an event-suppression guard
  // instead of a manual pick().
  const CLICK_SLOP = 4;
  let downAt = null;
  viewport.addEventListener('pointerdown', (e) => { downAt = { x: e.clientX, y: e.clientY }; }, true);
  viewport.addEventListener('click', (e) => {
    if (downAt && Math.hypot(e.clientX - downAt.x, e.clientY - downAt.y) > CLICK_SLOP) {
      e.stopPropagation();
      e.preventDefault();
      return;
    }
    // This is also where a real (non-drag) click on a card
    // has to be recovered, not just where a drag-release one gets
    // suppressed: `viewport.setPointerCapture(e.pointerId)` above (needed so
    // a drag that leaves the viewport's own bounds keeps receiving
    // pointermove) retargets EVERY later event for that pointer to
    // `viewport` itself once set — confirmed live via CDP that this isn't
    // just the pointer events the spec says capture governs, but the
    // mouseup/click compat events Blink derives from them too, contrary to
    // the spec carve-out for click/auxclick/dblclick. Concretely: e.target
    // here is `viewport`, on EVERY click, drag or not, so a card's own
    // click listener — which depends on the event bubbling up FROM the card
    // — never receives it and `onActivate` can never fire from a click.
    // Re-hit-test at the real client coordinates (unaffected by capture) and
    // invoke the real card's own onActivate directly — the exact function a
    // correctly-targeted click would have reached.
    // Guarded on `e.target === viewport` so this only ever substitutes for
    // a bubble path that capture has already broken; if some future/other
    // browser targets this click correctly on its own, this stays out of
    // the way and the card's native bubble-phase listener handles it as
    // normal, rather than firing (and toggling) twice.
    if (e.target !== viewport) return;
    const real = document.elementFromPoint(e.clientX, e.clientY);
    if (!real || real.closest('a, button')) return;
    const card = real.closest(activateSelector);
    if (card?.__onActivate) card.__onActivate();
  }, true);

  // The view, readable and settable from outside (Fit). fit(w, h) brings a drawing of w × h px (the world's own
  // size, gutter included) into the viewport the way Fit does: top-left corner, zoom = the least of the two
  // ratios, never above 1 and never below `floor` (default `min`). A caller may pass a lower `floor` (the by-
  // organisation chart: Fit shows the whole chart whatever the canvas); the manual range (`min` to `max`) is not changed.
  return {
    view: () => ({ x: panX, y: panY, z: zoom }),
    fit(contentW, contentH, { floor = min } = {}) {
      const w = Math.max(1, contentW);
      const h = Math.max(1, contentH);
      const vw = viewport.clientWidth || w;
      const vh = viewport.clientHeight || h;
      const lo = Math.min(min, Math.max(floor, 0.001));
      zoom = Math.max(lo, Math.min(1, vw / w, vh / h, max));
      panX = 0;
      panY = 0;
      apply();
    },
  };
}

// The three layers every graph needs: the viewport (clips, owns the gestures),
// the world (the one element pan/zoom transforms), and inside it the SVG edge
// layer UNDERNEATH the card layer (painted first). Returns
// { viewport, world, edgesSvg, cardsLayer }; the caller appends cards to
// cardsLayer, edge <path>s to edgesSvg, and calls bindPanZoom(viewport, world).
export function graphCanvas() {
  const edgesSvg = document.createElementNS(SVG_NS, 'svg');
  edgesSvg.setAttribute('class', 'sg-edges');
  const cardsLayer = el('div', { class: 'sg-cards' });
  const world = el('div', { class: 'sg-world' });
  world.append(edgesSvg, cardsLayer);
  const viewport = el('div', { class: 'sg-viewport' }, world);
  return { viewport, world, edgesSvg, cardsLayer };
}

// The band layer (graph × releases): an absolutely positioned div
// the caller fills with region elements (a release band, a stage band, a notice)
// and positions itself from measured sizes, like the cards. It lives in the
// world UNDER .sg-edges so a band is painted behind the edges and the cards and
// pans/zooms with them. Deliberately NOT part of graphCanvas(): a graph that
// never draws bands (every other caller) keeps exactly the DOM it always had.
//   attach(world) — put the layer first in `world` (idempotent); detach() — take it out.
export function regionLayer() {
  const element = el('div', { class: 'sg-regions' });
  return {
    element,
    attach(world) {
      if (element.parentNode === world && world.firstChild === element) return;
      world.insertBefore(element, world.firstChild ?? null);
    },
    detach() { element.remove(); },
  };
}
