// SPDX-License-Identifier: AGPL-3.0-or-later
// web/ui/edgeHandle.js — the resize handle that shows near the pointer (used by
// the side menu, the right rail and the bottom bar).
//
// Nothing is drawn at rest. While the pointer is within zonePx of the handle's
// centre line (and inside its span) the handle gets the class `is-near`, and a
// custom property `--edge-grip` says where along the handle the grip is drawn,
// so the grip follows the pointer. style.css's EDGE-HANDLE block draws the
// 2 px accent line and the grip for .is-near, :focus-visible and .is-dragging,
// after an 80 ms delay.
//
// This file does NOT resize anything: each handle keeps its own drag and
// keyboard code (the menu's is in app.js, the rail's in views/rightRail.js).
//
// ONE document pointermove listener serves every bound handle; it is added with
// the first bind and removed with the last unbind. A handle that has left the
// document (the shell is rebuilt on a repaint) is unbound when the next move
// finds it, so a caller that forgets to unbind leaks nothing.

export const EDGE_ZONE_PX = 20;

function boxOf(rect) {
  const left = rect.left ?? rect.x ?? 0;
  const top = rect.top ?? rect.y ?? 0;
  const right = rect.right ?? left + (rect.width ?? 0);
  const bottom = rect.bottom ?? top + (rect.height ?? 0);
  return { left, top, right, bottom };
}

// axis 'x': a vertical handle that resizes a width (the menu, the rail); its
// centre line is x = middle, its span runs from top to bottom.
// axis 'y': a horizontal handle that resizes a height (the bottom bar); its
// centre line is y = middle, its span runs from left to right.
// Inclusive: a pointer exactly zonePx away is near.
export function isNear(point, handleRect, axis = 'x', zonePx = EDGE_ZONE_PX) {
  if (!point || !handleRect) return false;
  const r = boxOf(handleRect);
  if (r.right <= r.left && r.bottom <= r.top) return false; // not laid out (display: none)
  if (axis === 'y') {
    const centre = (r.top + r.bottom) / 2;
    return point.x >= r.left && point.x <= r.right && Math.abs(point.y - centre) <= zonePx;
  }
  const centre = (r.left + r.right) / 2;
  return point.y >= r.top && point.y <= r.bottom && Math.abs(point.x - centre) <= zonePx;
}

// Where along the handle the grip is drawn (px from the span's start, clamped).
export function gripOffset(point, handleRect, axis = 'x') {
  const r = boxOf(handleRect);
  if (axis === 'y') return Math.min(r.right - r.left, Math.max(0, point.x - r.left));
  return Math.min(r.bottom - r.top, Math.max(0, point.y - r.top));
}

const bound = new Map(); // handle -> { axis, zonePx }
let listening = false;

function onMove(ev) {
  if (ev.pointerType === 'touch') return; // there is no hover on touch
  const point = { x: ev.clientX, y: ev.clientY };
  for (const [handle, opts] of [...bound]) {
    if (handle.isConnected === false) { unbind(handle); continue; }
    const rect = handle.getBoundingClientRect();
    const near = isNear(point, rect, opts.axis, opts.zonePx);
    handle.classList.toggle('is-near', near);
    if (near) handle.style?.setProperty?.('--edge-grip', `${Math.round(gripOffset(point, rect, opts.axis))}px`);
  }
}

function unbind(handle) {
  if (!bound.delete(handle)) return;
  handle.classList.remove('is-near');
  if (bound.size === 0 && listening) {
    document.removeEventListener('pointermove', onMove);
    listening = false;
  }
}

// bindEdgeHandle(handle, { axis, zonePx }) -> unbind
export function bindEdgeHandle(handle, { axis = 'x', zonePx = EDGE_ZONE_PX } = {}) {
  bound.set(handle, { axis, zonePx });
  if (!listening) {
    document.addEventListener('pointermove', onMove);
    listening = true;
  }
  return function unbindHandle() { unbind(handle); };
}

// Test seam: how many handles are bound.
export function _boundCount() {
  return bound.size;
}
