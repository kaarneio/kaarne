// SPDX-License-Identifier: AGPL-3.0-or-later
// The session page's tab strip.
//
// The page lists every session sharing a work item (an ad-hoc scope can be
// ~25). It used to reuse the in-page filter-tab classes (.tabs/.tab), which
// have no nowrap/min-width, so every button shrank to its longest word and
// the titles wrapped one word per line. This component owns its OWN classes
// (.session-tabs/.session-tab — see style.css): one row at every width, a
// tab is one ellipsised line with the full title as its tooltip, the strip
// scrolls sideways, and past 8 sessions an "All (N)" button opens a
// filterable list. Presentation only — WHICH sessions are listed is the
// caller's decision, untouched here.
//
// Keyboard: the strip is a roving-tabindex tablist (active tab tabindex 0,
// the rest -1; Left/Right/Home/End move focus, Enter/Space opens); the
// "All (N)" button is the next Tab stop after it. Pure DOM, no innerHTML.

import { el, replace } from '../dom.js';

// More than this many sessions and the "All (N)" list appears.
export const MORE_THRESHOLD = 8;

// How many animation frames (~2 s at 60 Hz) the mount-time reveal waits for the
// strip to be attached to the document before giving up.
export const REVEAL_MAX_FRAMES = 120;

// Which sessions the
// strip lists. Only a REAL work item has a strip: a row with no origin (an
// ad-hoc session, a quick chat) gets none — its delegation family is the
// child-agent strip. For a row with an origin, the strip is the sessions of
// that same origin (kind + id) among `rows`, minus quick chats, plus `row`
// itself — always, even if it is not among the fetched (500-newest) rows or is
// itself flagged quick. Oldest first. Returns [] when there is no strip; the
// caller renders the strip only for 2 or more.
export function siblingSessions(row, rows) {
  if (!row || !row.origin) return [];
  const key = (r) => `${r.origin.kind}:${r.origin.id}`;
  const want = key(row);
  const byId = new Map();
  for (const r of rows || []) {
    if (r && r.origin && !r.isQuick && key(r) === want) byId.set(r.sessionId, r);
  }
  byId.set(row.sessionId, row); // the by-id copy is the fresher one
  return [...byId.values()].sort((a, b) => (a.createdAt < b.createdAt ? -1 : 1));
}

function tabLabel(s) {
  return s.title || String(s.sessionId).slice(0, 8);
}

// One word for the state — also what the tooltip and the dot's aria text say,
// so the state is never colour alone.
export function sessionTabState(s) {
  if (s.needsInput) return 'needs input';
  return s.status || 'unknown';
}

function dotClass(s) {
  if (s.needsInput) return 'input';
  if (s.status === 'running') return 'running';
  if (s.status === 'killed') return 'killed';
  return 'done';
}

function stateDot(s) {
  return el('span', { class: 'session-tab-dot session-tab-dot-' + dotClass(s), 'aria-hidden': 'true' });
}

// needs-input first, then running, then newest first.
export function sortForList(sessions) {
  const rank = (s) => (s.needsInput ? 0 : s.status === 'running' ? 1 : 2);
  return [...sessions].sort((a, b) => {
    const r = rank(a) - rank(b);
    if (r !== 0) return r;
    return String(b.createdAt || '').localeCompare(String(a.createdAt || ''));
  });
}

export function sessionTabStrip({ sessions, activeId, onOpen }) {
  const open = (s) => { if (typeof onOpen === 'function') onOpen(s); };

  const strip = el('div', { class: 'session-tabs', role: 'tablist', 'aria-label': 'Sessions in this work item' });
  const tabs = [];
  // The roving stop is the active tab; if the active session is not in the
  // list at all, fall back to the first tab so the strip stays reachable.
  const activeIdx = Math.max(0, sessions.findIndex((s) => s.sessionId === activeId));

  const setRoving = (idx) => {
    tabs.forEach((t, i) => t.setAttribute('tabindex', i === idx ? '0' : '-1'));
  };
  const focusTab = (idx) => {
    const t = tabs[idx];
    if (!t) return;
    setRoving(idx);
    t.focus();
    if (typeof t.scrollIntoView === 'function') t.scrollIntoView({ inline: 'nearest', block: 'nearest' });
  };

  sessions.forEach((s, i) => {
    const selected = s.sessionId === activeId;
    const label = tabLabel(s);
    const tab = el('button', {
      class: 'session-tab' + (selected ? ' active' : ''),
      type: 'button',
      role: 'tab',
      'aria-selected': selected ? 'true' : 'false',
      tabindex: i === activeIdx ? '0' : '-1',
      title: `${label} — ${sessionTabState(s)}`,
      onclick: () => open(s),
      onkeydown: (e) => {
        const k = e.key;
        if (k === 'ArrowRight') { e.preventDefault(); focusTab((i + 1) % tabs.length); }
        else if (k === 'ArrowLeft') { e.preventDefault(); focusTab((i - 1 + tabs.length) % tabs.length); }
        else if (k === 'Home') { e.preventDefault(); focusTab(0); }
        else if (k === 'End') { e.preventDefault(); focusTab(tabs.length - 1); }
        else if (k === 'Enter' || k === ' ') {
          // preventDefault stops the browser's own synthesized click, so
          // onOpen fires exactly once.
          e.preventDefault();
          open(s);
        }
      },
      // Space's synthesized click fires on keyup; keydown's preventDefault
      // alone does not stop it in every browser.
      onkeyup: (e) => { if (e.key === ' ') e.preventDefault(); },
    }, stateDot(s), el('span', { class: 'session-tab-label' }, label));
    tabs.push(tab);
    strip.append(tab);
  });

  const bar = el('div', { class: 'session-tabs-bar' }, strip);

  // Bring the active tab into view once it is actually in the document. The
  // caller may append the strip LATER (the session page awaits a sibling fetch
  // first), and scrollIntoView on a detached node does nothing — so keep trying
  // one frame at a time until the strip is connected, for a bounded number of
  // frames so a strip that is never attached cannot loop forever.
  if (tabs[activeIdx] && typeof tabs[activeIdx].scrollIntoView === 'function') {
    const tab = tabs[activeIdx];
    const reveal = () => tab.scrollIntoView({ inline: 'nearest', block: 'nearest' });
    if (typeof requestAnimationFrame !== 'function') reveal();
    else {
      let frames = 0;
      const tick = () => {
        if (tab.isConnected !== false) { reveal(); return; }
        if (++frames < REVEAL_MAX_FRAMES) requestAnimationFrame(tick);
      };
      requestAnimationFrame(tick);
    }
  }

  if (sessions.length > MORE_THRESHOLD) bar.append(...moreList(sessions, activeId, open));
  return bar;
}

// The "All (N)" button and its popover list. Returned as [button, panel] so
// the button is the strip's next Tab stop.
function moreList(sessions, activeId, open) {
  const sorted = sortForList(sessions);
  const rows = el('div', { class: 'session-tabs-rows' });
  const filter = el('input', {
    class: 'session-tabs-filter', type: 'search',
    placeholder: 'Filter sessions', 'aria-label': 'Filter sessions',
  });
  const panel = el('div', { class: 'session-tabs-list', role: 'dialog', 'aria-label': 'All sessions' }, filter, rows);
  panel.hidden = true;
  const button = el('button', {
    class: 'session-tabs-more', type: 'button',
    'aria-haspopup': 'dialog', 'aria-expanded': 'false',
  }, `All (${sessions.length})`);

  const rowButtons = () => rows.querySelectorAll('button');
  const paintRows = () => {
    const q = filter.value.trim().toLowerCase();
    const shown = sorted.filter((s) => !q || tabLabel(s).toLowerCase().includes(q));
    if (!shown.length) { replace(rows, el('p', { class: 'session-tabs-empty' }, 'No sessions match.')); return; }
    replace(rows, shown.map((s) => el('button', {
      class: 'session-tabs-row' + (s.sessionId === activeId ? ' active' : ''),
      type: 'button',
      title: `${tabLabel(s)} — ${sessionTabState(s)}`,
      onclick: () => { close(false); open(s); },
    }, stateDot(s), el('span', { class: 'session-tab-label' }, tabLabel(s)),
      el('span', { class: 'session-tabs-row-state' }, sessionTabState(s)))));
  };

  const onDocPointer = (e) => {
    if (!panel.contains(e.target) && !button.contains(e.target)) close(false);
  };
  function close(refocus) {
    if (panel.hidden) return;
    panel.hidden = true;
    button.setAttribute('aria-expanded', 'false');
    document.removeEventListener('pointerdown', onDocPointer);
    if (refocus) button.focus();
  }
  function openPanel() {
    filter.value = '';
    paintRows();
    panel.hidden = false;
    button.setAttribute('aria-expanded', 'true');
    document.addEventListener('pointerdown', onDocPointer);
    filter.focus();
  }

  button.addEventListener('click', () => (panel.hidden ? openPanel() : close(true)));
  filter.addEventListener('input', paintRows);
  panel.addEventListener('keydown', (e) => {
    if (e.key === 'Escape') { e.preventDefault(); e.stopPropagation(); close(true); return; }
    if (e.key !== 'ArrowDown' && e.key !== 'ArrowUp') return;
    const items = [filter, ...rowButtons()];
    const at = items.indexOf(document.activeElement);
    const next = items[e.key === 'ArrowDown' ? Math.min(at + 1, items.length - 1) : Math.max(at - 1, 0)];
    if (next) { e.preventDefault(); next.focus(); }
  });
  return [button, panel];
}
