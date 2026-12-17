// SPDX-License-Identifier: AGPL-3.0-or-later
// chat-style "follow the tail" for a message list that
// is re-drawn in place (the Inbox thread view and the channel view, views/inbox.js and
// views/channels.js).
//
// The rule (chat convention):
//   - the first draw of a thread lands at the bottom (newest);
//   - a message that arrives while the reader is at, or near (within a third of the
//     visible height), the bottom scrolls the list down to it;
//   - a message that arrives while the reader has scrolled UP does not move anything: a
//     "N new messages ↓" pill sits at the bottom edge instead; clicking it scrolls down, and
//     it disappears as soon as the bottom is reached by any means;
//   - the reader's own send always scrolls down (`force`);
//   - STICKY: the list stays "pinned" to the tail from the moment it is scrolled down until the
//     READER scrolls away (a scroll event that leaves the near band). A list that grows under a
//     pinned reader without any scroll event (an image or a card laying out after the jump)
//     does not unpin them, so the next message still follows;
//   - REMEMBERED: with a `memoryKey` (one per thread) the position is kept across a re-mount
//     (leave the page and come back, pick another thread and return). A reader who was scrolled
//     up gets their scrollTop back and a pill for what arrived meanwhile; one who was at the
//     tail lands at the (new) tail.
//
// CH-SCROLL: the post list is its own scroll box (style.css .inbox-posts-scroll: max-height +
// overflow auto), so the follow moves the LIST, never the page or the panel around it. The
// scroller is found at use time — the anchor itself when it scrolls, else its nearest ancestor
// with overflow auto/scroll, else the document — or handed in (`scroller`, the test seam). Nothing here polls: it acts on the calls the view makes
// and on the scroll event of its scroller.

import { el } from '../dom.js';

// The "near the bottom" band: a third of the visible height. Reaching the bottom (clears the
// pill) is stricter — a few pixels of slack for sub-pixel scrollTop rounding.
const NEAR_FRACTION = 1 / 3;
const AT_BOTTOM_SLACK_PX = 24;

function isDocumentScroller(scroller) {
  const doc = globalThis.document;
  return Boolean(scroller && doc && (scroller === doc.scrollingElement || scroller === doc.documentElement || scroller === doc.body));
}

// The scroller of `node`: `node` itself when it is a scroll box (the post list owns
// its scroll), else its nearest scrolling ancestor; the document's scrolling element when none
// is (or when there is no layout engine to ask).
export function findScroller(node) {
  const doc = globalThis.document;
  const style = globalThis.getComputedStyle ?? globalThis.window?.getComputedStyle;
  if (typeof style !== 'function') return doc?.scrollingElement ?? null;
  // A view is mounted into a slot before the slot is attached to the page; a detached
  // node has no layout (every overflow reads 'visible'), so "no scrolling ancestor" would send the
  // first scroll to the DOCUMENT and drag the whole page down. Nothing scrolls yet: the
  // toBottom() retry (next animation frame) lands it once the slot is in place.
  if (node && node.isConnected === false) return null;
  for (let n = node; n && n.nodeType === 1; n = n.parentNode) {
    if (n === doc?.body || n === doc?.documentElement) break;
    if (/(auto|scroll|overlay)/.test(style.call(globalThis, n).overflowY || '')) return n;
  }
  return doc?.scrollingElement ?? null;
}

// Reader positions by memoryKey: { top, pinned, seen } where `seen` is how many messages the
// reader had been shown. In-page memory only (a reload starts at the tail), bounded.
const MEMORY_CAP = 200;
const memory = new Map();
function remember(key, entry) {
  if (!key) return;
  memory.delete(key);
  memory.set(key, entry);
  while (memory.size > MEMORY_CAP) memory.delete(memory.keys().next().value);
}
export function _resetScrollMemory() { memory.clear(); }
export function _recalled(key) { return memory.get(key) ?? null; }

// How far the scroller's content extends below its visible bottom edge, in px.
const gapBelow = (s) => s.scrollHeight - s.scrollTop - s.clientHeight;
const isNear = (s) => gapBelow(s) <= Math.max(AT_BOTTOM_SLACK_PX, s.clientHeight * NEAR_FRACTION);

// createTailFollow({ anchor, scroller? }) -> {
//   pill        the pill's wrapper: place it in the view between the messages and the composer
//   toBottom()  scroll to the newest (the first draw)
//   update(draw, added, { force }?)  run `draw()` (the in-place re-render of the list) around
//               the bookkeeping: `added` = how many messages are new at the bottom
//   destroy()
// }
// `anchor` is any node of the view; its ancestors say what scrolls.
export function createTailFollow({ anchor, scroller = null, memoryKey = null } = {}) {
  let unseen = 0;
  let pinned = true; // the reader follows the tail until a scroll event of theirs says otherwise
  let knownTop = 0;  // the scrollTop this follow last wrote or saw: a LOWER one is the reader moving up
  let total = 0;     // messages the list holds (open({count}) + every update's `added`)
  let listening = null; // { target, fn }
  let destroyed = false;

  const pillButton = el('button', { class: 'inbox-newpill-btn', type: 'button' }, '');
  const pill = el('div', { class: 'inbox-newpill' }, pillButton);

  const scrollerNow = () => scroller ?? findScroller(anchor);

  function paintPill() {
    pill.hidden = unseen <= 0;
    pillButton.textContent = unseen > 0 ? `${unseen} new message${unseen === 1 ? '' : 's'} ↓` : '';
  }

  const keep = (top) => remember(memoryKey, { top, pinned, seen: Math.max(0, total - unseen) });

  function scrollDown() {
    const s = scrollerNow();
    if (!s) return;
    s.scrollTop = s.scrollHeight;
    pinned = true;
    knownTop = s.scrollTop;
    keep(s.scrollTop);
  }

  function onScroll() {
    const s = scrollerNow();
    if (!s) return;
    pinned = isNear(s);
    knownTop = s.scrollTop;
    if (unseen > 0 && gapBelow(s) <= AT_BOTTOM_SLACK_PX) { unseen = 0; paintPill(); }
    keep(s.scrollTop);
  }

  // Attach to the scroller's scroll event (once per scroller; a re-parented view re-attaches).
  function listen() {
    const s = scrollerNow();
    if (!s) return;
    const target = isDocumentScroller(s) ? (globalThis.window ?? s) : s;
    if (listening?.target === target) return;
    if (listening) listening.target.removeEventListener?.('scroll', listening.fn);
    target.addEventListener?.('scroll', onScroll);
    listening = { target, fn: onScroll };
  }

  const nearBottom = () => {
    const s = scrollerNow();
    if (!s) return true; // nothing scrolls (or nothing is laid out): there is no "above" to protect
    return isNear(s);
  };

  pillButton.addEventListener('click', () => {
    scrollDown();
    unseen = 0;
    paintPill();
  });

  paintPill();

  return {
    pill,
    toBottom() {
      if (destroyed) return;
      listen();
      scrollDown();
      // A panel that is not laid out yet (folded, or mounted a frame early) has no height to
      // scroll in: pin again once the browser has laid it out.
      globalThis.requestAnimationFrame?.(() => { if (!destroyed) { listen(); scrollDown(); } });
    },
    // The first draw of a view: the remembered place of this list when its reader had scrolled
    // up (and a pill for what arrived since), else the tail. `count` = messages drawn now.
    open({ count = 0 } = {}) {
      if (destroyed) return;
      listen();
      const saved = memoryKey ? memory.get(memoryKey) : null;
      total = count;
      if (!saved || saved.pinned) { this.toBottom(); return; }
      pinned = false;
      unseen = Math.max(0, count - (saved.seen ?? count));
      paintPill();
      const put = () => {
        const s = scrollerNow();
        if (s && s.scrollTop !== saved.top) s.scrollTop = saved.top;
      };
      put();
      // The panel may not be laid out yet (a clamped write): put it back once it is.
      globalThis.requestAnimationFrame?.(() => { if (!destroyed) { listen(); put(); } });
    },
    update(draw, added = 0, { force = false } = {}) {
      if (destroyed) { draw(); return; }
      listen();
      // A reader who moved up since we last looked (a scroll event not delivered yet) is unpinned;
      // a list that merely grew under them (scrollTop unchanged) is not.
      const cur = scrollerNow();
      if (pinned && cur && cur.scrollTop < knownTop) pinned = false;
      const stick = force || (pinned && cur != null) || nearBottom();
      draw();
      total += added;
      // Nothing new -> nothing moves (a re-draw that adds no message never yanks the reader).
      if (stick && (force || added > 0)) {
        scrollDown();
        unseen = 0;
      } else if (!stick && added > 0) {
        unseen += added;
      }
      paintPill();
      const s = scrollerNow();
      if (s) keep(s.scrollTop);
    },
    destroy() {
      destroyed = true;
      if (listening) listening.target.removeEventListener?.('scroll', listening.fn);
      listening = null;
    },
    // test seam
    _unseen: () => unseen,
  };
}
