// SPDX-License-Identifier: AGPL-3.0-or-later
// The little glue the four work pages (Plans, a plan, Tasks,
// Questions) share on top of panelPage() (web/ui/page.js).
//
// A panel body is painted by a function that can run again: the page patches
// the panel a change touches (an answered question, a changed task status) and
// leaves every other panel — its open/collapsed state, its scroll, a half
// typed ruling — alone, instead of replacing the whole page.
//
// paintSet().def(id, title, paint, extra?) -> a panelHost def. `paint(body)`
// runs when the panel first mounts (a collapsed panel mounts on first expand,
// so a collapsed panel costs nothing until it is opened) and again on every
// repaint(id) / repaintAll(). The def is keepMounted, so the body survives a
// collapse. A panel that is not mounted yet has nothing to repaint.
//
// Kit/view glue only: no request is made here.

import { replace } from '../dom.js';

export function paintSet() {
  const live = new Map(); // id -> { body, paint }
  return {
    def(id, title, paint, extra = {}) {
      return {
        id, title, keepMounted: true, ...extra,
        mount(body) {
          live.set(id, { body, paint });
          paint(body);
          return { unmount: () => { live.delete(id); } };
        },
      };
    },
    repaint(id) {
      const entry = live.get(id);
      if (entry) entry.paint(entry.body);
    },
    repaintAll() {
      for (const { body, paint } of live.values()) paint(body);
    },
    isMounted: (id) => live.has(id),
  };
}

// The open ('open') questions only: a badge counts what waits for a ruling,
// never the answered or withdrawn ones.
export const isOpenQuestion = (qq) => qq.status === 'open';

// panelHost badge for "N open questions"; null clears it (no badge at 0).
export function openQuestionsBadge(n) {
  return n > 0 ? { tone: 'warning', count: n, label: 'open' } : null;
}

// Inserts a filter row between the page's toolbar and its panels (panelPage has
// no slot for page-level filters; the mock-up shows them in the page head).
// The node gets the hook class ui-filter-row: on a page
// that opts into the card system, style.css's V2-BASE block draws a .card filter
// row as a strip; on every other page the class matches nothing.
export function addFilterRow(page, node) {
  if (node) {
    node.classList?.add('ui-filter-row');
    page.element.insertBefore(node, page.host.element);
  }
  return node;
}

// A mount point the view can hand the router: the page element, and the
// teardown that stops everything the page started.
export function mountPage(container, page, extraTeardown = null) {
  replace(container, page.element);
  return () => {
    try { extraTeardown?.(); } finally { page.destroy(); }
  };
}
