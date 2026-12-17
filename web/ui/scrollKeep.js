// SPDX-License-Identifier: AGPL-3.0-or-later
// web/ui/scrollKeep.js — an action that removes DOM and
// then redraws (delete, collapse, fold, a filter change, a list reload) must leave
// the page where the user was. The browser only loses the position when the page
// gets SHORTER between two layouts (a "Loading…" card in place of a tall list), so
// the fix is to remember the position before and put it back after:
//
//   const snap = captureScroll([listPane]);   // window + any inner scroller
//   …remove / reload / redraw…
//   restoreScroll(snap);
//   await keepScroll(() => reload(), { containers: [listPane] });  // the same, around an async step
//
// Nothing here ever calls focus() or scrollIntoView(); restoring writes only when the
// position actually moved, so an untouched page gets no scroll event.

const winOf = () => (typeof window === 'undefined' ? null : window);

export function captureScroll(containers = []) {
  const w = winOf();
  return {
    x: w?.scrollX ?? 0,
    y: w?.scrollY ?? 0,
    containers: containers.filter(Boolean).map((node) => [node, node.scrollTop ?? 0]),
  };
}

export function restoreScroll(snap) {
  if (!snap) return;
  const w = winOf();
  if (w && typeof w.scrollTo === 'function' && ((w.scrollY ?? 0) !== snap.y || (w.scrollX ?? 0) !== snap.x)) {
    w.scrollTo(snap.x, snap.y);
  }
  for (const [node, top] of snap.containers) {
    if (node.isConnected !== false && (node.scrollTop ?? 0) !== top) node.scrollTop = top;
  }
}

// Runs fn (sync or async), then restores — once now, and once more after the next
// frame, because a layout that settles late (images, a panel's own mount) can move
// the page again right after the first restore.
export async function keepScroll(fn, { containers = [] } = {}) {
  const snap = captureScroll(containers);
  try {
    return await fn();
  } finally {
    restoreScroll(snap);
    const raf = winOf()?.requestAnimationFrame;
    if (typeof raf === 'function') raf.call(winOf(), () => restoreScroll(snap));
  }
}
