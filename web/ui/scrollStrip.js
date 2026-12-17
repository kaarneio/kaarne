// SPDX-License-Identifier: AGPL-3.0-or-later
// A line of cards that scrolls sideways with no
// scrollbar drawn, as ONE shared module. It is the strip of the Sessions bar
// (web/orchestratorBar.js: bindTrack, page, updateOverflow, stripOverflow — moved
// here, not copied) and the strip of the board's gate row (web/views/boardGate.js:
// the queued jobs). The module owns the behaviour; each caller owns its DOM and
// its CSS (ORCHBAR-STRIP, GATE-QUEUE-STRIP): the track (the scrolling element),
// an optional strip around it that carries has-left / has-right (the CSS fade),
// and a count button at each end.
//
//   stripOverflow(itemRects, viewRect)   pure: how many items are cut off on each side
//   bindScrollStrip(track, opts)         the wheel, the keys, the pointer drag, focus
//   pageStrip(track, dir)                one page sideways (the count buttons)
//   updateStripCounts(parts)             the fade flags and the two counts, from the layout

import { el, replace } from '../dom.js';

// How many items are cut off on each side of the visible part of the line.
// itemRects / viewRect: { left, right } (a DOMRect will do). An item that is cut
// at all counts on its side; one px of slack absorbs sub-pixel layout.
export function stripOverflow(itemRects, viewRect) {
  let left = 0;
  let right = 0;
  if (!viewRect) return { left, right };
  for (const r of itemRects ?? []) {
    if (!r) continue;
    if (r.left < viewRect.left - 1) left += 1;
    else if (r.right > viewRect.right + 1) right += 1;
  }
  return { left, right };
}

// One arrow-key step: the width of the first item and the gap after it (6 px, the
// bar's), or a fallback while nothing is measurable.
function itemStep(track, itemSelector, gap) {
  const first = track.querySelector(itemSelector);
  const w = first?.getBoundingClientRect?.().width;
  return w > 0 ? Math.round(w) + gap : 222;
}

// Wires `track`: an up/down wheel moves the line sideways while it can still move
// that way (at either end the event is left alone, so the page scrolls); with the
// track itself focused ArrowLeft / ArrowRight move it an item, Home / End jump; a
// pointer drag of more than 5 px scrolls and is not a click on what is under it;
// a focused item is scrolled into view. `onScroll()` is called after every move
// (and on the native scroll event), so the caller can remember the offset and
// re-count. itemSelector names the items; gap is the px between two of them.
export function bindScrollStrip(track, { itemSelector, onScroll = () => {}, gap = 6 } = {}) {
  track.addEventListener('scroll', () => onScroll());
  track.addEventListener('wheel', (e) => {
    if (Math.abs(e.deltaY) <= Math.abs(e.deltaX)) return;
    const dy = e.deltaMode === 1 ? e.deltaY * 16 : e.deltaMode === 2 ? e.deltaY * track.clientWidth : e.deltaY;
    const before = track.scrollLeft;
    track.scrollLeft = before + dy;
    if (track.scrollLeft !== before) {
      e.preventDefault();
      onScroll();
    }
  }, { passive: false });
  track.addEventListener('keydown', (e) => {
    if (e.target !== track) return;
    if (e.key === 'ArrowRight') track.scrollLeft += itemStep(track, itemSelector, gap);
    else if (e.key === 'ArrowLeft') track.scrollLeft -= itemStep(track, itemSelector, gap);
    else if (e.key === 'Home') track.scrollLeft = 0;
    else if (e.key === 'End') track.scrollLeft = track.scrollWidth;
    else return;
    e.preventDefault();
    onScroll();
  });
  // A pointer drag of more than 5 px scrolls and is not a click on an item.
  let d = null;
  let moved = false;
  track.addEventListener('pointerdown', (e) => {
    if (e.button !== 0 || e.pointerType === 'touch') return; // touch scrolls natively
    d = { x: e.clientX, left: track.scrollLeft, id: e.pointerId };
    moved = false;
  });
  track.addEventListener('pointermove', (e) => {
    if (!d) return;
    const dx = e.clientX - d.x;
    if (!moved && Math.abs(dx) > 5) {
      moved = true;
      track.classList.add('is-dragging');
      track.setPointerCapture?.(d.id);
    }
    if (moved) {
      track.scrollLeft = d.left - dx;
      onScroll();
    }
  });
  const end = () => {
    if (d && moved) track.classList.remove('is-dragging');
    d = null;
  };
  track.addEventListener('pointerup', end);
  track.addEventListener('pointercancel', end);
  track.addEventListener('click', (e) => {
    if (!moved) return;
    e.preventDefault();
    e.stopPropagation();
    moved = false;
  }, true);
  track.addEventListener('dragstart', (e) => e.preventDefault());
  // Tab through the items: the focused one is scrolled into view.
  track.addEventListener('focusin', (e) => {
    const item = e.target?.closest?.(itemSelector);
    if (item && item !== track) item.scrollIntoView?.({ block: 'nearest', inline: 'nearest' });
  });
}

// One page: 80 % of the visible width, at least 200 px.
export function pageStrip(track, dir) {
  const step = Math.max(200, Math.round((track.clientWidth || 0) * 0.8));
  track.scrollLeft += dir * step;
}

// The count of a side is shown only while items are cut off on that side; the
// fade (has-left / has-right on `strip`) follows the same two flags.
//   parts: { track, strip, countL, countR, itemSelector, noun, moreClass, slotL, slotR }
//   noun       what is counted ("session", "queued job"), pluralised with an s
//   moreClass  the class of the " more" span in the right count (a caller's CSS
//              can hide it where the slot is narrow)
//   slotL/slotR  optional: the box around a count button, for a caller whose slot takes
//              room only while its count shows (the board's gate row). A chip that appears
//              narrows the track, which changes what is cut off — so the counts are measured,
//              the chips applied, and measured again against the track as it now is, until a
//              pass changes nothing (MAX_SETTLE_PASSES at most; a chip can only make the
//              track narrower, so a side that is cut stays cut and the passes settle at once).
//              Without slots the layout does not move and one pass is the answer.
export const MAX_SETTLE_PASSES = 4;
export function updateStripCounts({ track, strip, countL, countR, itemSelector, noun = 'session', moreClass = 'strip-more', slotL = null, slotR = null }) {
  const passes = slotL || slotR ? MAX_SETTLE_PASSES : 1;
  for (let pass = 0; pass < passes; pass += 1) {
    const view = track.getBoundingClientRect?.();
    const rects = Array.from(track.querySelectorAll(itemSelector), (c) => c.getBoundingClientRect());
    const { left, right } = stripOverflow(rects, view);
    const max = (track.scrollWidth || 0) - (track.clientWidth || 0);
    const cutLeft = track.scrollLeft > 1;
    const cutRight = track.scrollLeft < max - 1;
    strip.classList.toggle('has-left', cutLeft);
    strip.classList.toggle('has-right', cutRight);
    const hideL = !(cutLeft && left > 0);
    const hideR = !(cutRight && right > 0);
    const moved = countL.hidden !== hideL || countR.hidden !== hideR;
    countL.hidden = hideL;
    countR.hidden = hideR;
    if (slotL) slotL.hidden = hideL;
    if (slotR) slotR.hidden = hideR;
    countL.textContent = `‹ ${left}`;
    countL.title = `${left} ${noun}${left === 1 ? '' : 's'} out of view on the left — click scrolls one page`;
    replace(countR, `${right}`, el('span', { class: moreClass }, ' more'), ' ›');
    countR.title = `${right} ${noun}${right === 1 ? '' : 's'} out of view on the right — click scrolls one page`;
    if (!moved) break;
  }
}
