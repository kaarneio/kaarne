// SPDX-License-Identifier: AGPL-3.0-or-later
// web/ui/panels.js — the DOM half of the panel kit (the pure half is
// panelLayout.js). panelHost(layout, defs) renders a vertical stack of panels,
// each in one of three states (expanded / collapsed / hidden), with drag +
// keyboard resize between expanded neighbours and a toolbar that shows/hides
// them.
//
// Generic on purpose: no session-specific assumption anywhere;
// the orchestrator board can reuse it. A panel NEVER changes the layout by
// itself: setBadge()/setSummary() only decorate; the user (or the
// consumer's own explicit layout.set call) changes state.
//
// Flow mode: panelHost(layout, defs, { flow: true }) — an expanded
// panel is as tall as its content (the kit does not scroll its body), there are
// no separators, no inline flex-grow, and the host installs no height
// ResizeObserver (the consumer calls layout.setAccordion itself). Adding the
// class panel-host-grid to a flow host lays the panels out as columns; the
// consumer removes it again for one column.
//
// Dynamic set: host.addPanel(def) / host.removePanel(id) change the panels
// after creation (every toolbar follows). The layout's id set is separate:
// call layout.ensure(id, …) before addPanel and layout.forget(id) after
// removePanel — a panel the layout does not know shows as hidden.
//
// def = { id, title, icon?, keepMounted?, mount(body) -> { unmount?, onShown?,
//         onHidden? } | void }
//   icon: a dom.js icon() name (string) or an el()-built node (cloned per use).
//   keepMounted:true  — the body mounts the first time the panel is expanded
//     and then lives on through collapse/hide (the body element just gets the
//     `hidden` attribute); onHidden()/onShown() fire on later visibility
//     changes (not on the first mount — mount itself is that moment).
//   keepMounted:false — mounted on expand, unmount()ed on collapse/hide (the
//     same "an idle tenant costs nothing" rule rightRail.js uses).
//   actions?: a node placed in the header, before the hide button, for a
//     control that belongs to the panel (a filter, a "new" button). It is not
//     part of the toggle, so using it never collapses or expands the panel.
//   noHide?: true — no hide button and no toolbar button; the panel is only
//     expanded or collapsed. The layout (panelLayout.js is not edited) may
//     still store 'hidden' for it (layout.solo() of another panel does); a
//     noHide panel whose stored state is 'hidden' is DRAWN collapsed.
//   summaryCollapsedOnly?: true — the summary line (setSummary) shows only
//     while the panel is collapsed (the header then tells the count; when it
//     is open the body does).
//   fit?: true — an expanded fit panel is as tall as its content, up to the
//     share it would have had by weight (paintShares writes its max-height);
//     beyond that its body scrolls. It takes no weight (flex-grow 0), and a
//     separator beside it is not drawn, so nothing resizes it. An empty fit
//     panel is its header only (style.css PANEL-KIT). Ignored by a flow host.
//   A host whose defs use none of these behaves exactly as before.
//
// CSP (rightRail.js:23-26): no el(..., {style:'…'}) strings — all layout is
// style.css's .panel* rules; the only inline styles are per-property writes
// (root.style.flexGrow = …), which the CSP allows.

import { el, replace, clear, icon as iconNode } from '../dom.js';

const EMPTY_TEXT = 'Everything is hidden — use the toolbar';
const MIN_PANEL_PX = 120; // 7.5rem, mirrors the CSS min-height
const MIN_PAIR_FRACTION = 0.1; // keyboard resize never takes a panel under 10% of its pair
const KEY_STEP_FRACTION = 0.05;
const ACCORDION_BELOW_PX = 600;

let uid = 0;

function iconFor(spec) {
  if (spec == null) return null;
  if (typeof spec === 'string') return iconNode(spec);
  return typeof spec.cloneNode === 'function' ? spec.cloneNode(true) : null;
}

// Visible text: the count when there is one, else the label.
function badgeText(b) {
  if (!b) return '';
  return b.count != null ? String(b.count) : String(b.label ?? '');
}

// Spoken form: "3 waiting" when both are given.
function badgeSpoken(b) {
  if (!b) return '';
  if (b.count != null && b.label) return `${b.count} ${b.label}`;
  return badgeText(b);
}

// The badge as shown in a header or a toolbar button: a dot + text, never
// colour alone; `pulse` adds a class a prefers-reduced-motion-guarded
// animation hangs off.
function badgeNode(b) {
  const tone = b.tone ?? 'neutral';
  return el('span', {
    class: `panel-badge panel-badge-${tone}${b.pulse ? ' panel-badge-pulse' : ''}`,
    title: badgeSpoken(b) || null,
  }, el('span', { class: 'panel-badge-dot', 'aria-hidden': 'true' }), badgeText(b));
}

// `pressedWhen`: which layout states draw a toolbar button as pressed (aria-pressed="true"); the default is every state but
// 'hidden' (the kit's own reading: the card is on the page). The Cockpit's section chips read "on" only while the content is shown ('expanded').
export function panelHost(layout, defs, { flow = false, pressedWhen = null } = {}) {
  const isPressed = (state) => (pressedWhen ? pressedWhen(state) === true : state !== 'hidden');
  const id0 = ++uid;
  let seq = 0; // never reused, so a removed + re-added id gets a fresh DOM id
  const items = []; // in def order
  const byId = new Map();
  const toolbars = [];

  const emptyLine = el('p', { class: 'panel-host-empty muted' }, EMPTY_TEXT);
  emptyLine.hidden = true;
  const element = el('div', { class: flow ? 'panel-host panel-host-flow' : 'panel-host' });

  function addItem(def) {
    if (!def || typeof def.id !== 'string' || byId.has(def.id)) return null;
    const domId = `panel-${id0}-${seq++}`;
    const chevron = el('span', { class: 'panel-chevron', 'aria-hidden': 'true' }, '▸');
    const toggle = el('button', {
      class: 'panel-header-toggle', type: 'button',
      'aria-expanded': 'false', 'aria-controls': `${domId}-body`,
    }, chevron, el('span', { class: 'panel-title', id: `${domId}-title` }, def.title ?? def.id));
    const summarySlot = el('span', { class: 'panel-summary' });
    const badgeSlot = el('span', { class: 'panel-badge-slot' });
    const hideBtn = def.noHide ? null : el('button', {
      class: 'panel-hide-btn', type: 'button',
      'aria-label': `Hide ${def.title ?? def.id}`, title: `Hide ${def.title ?? def.id}`,
    }, '×');
    const actionsSlot = def.actions ? el('span', { class: 'panel-actions' }, def.actions) : null;
    const header = el('div', { class: 'panel-header' }, toggle, summarySlot, badgeSlot, actionsSlot, hideBtn);
    const body = el('div', { class: 'panel-body', id: `${domId}-body`, role: 'region', 'aria-labelledby': `${domId}-title` });
    body.hidden = true;
    const classes = ['panel', def.noHide ? 'panel-nohide' : '', def.fit === true && !flow ? 'panel-fit' : ''].filter(Boolean).join(' ');
    const root = el('section', { class: classes, 'data-panel-id': def.id, 'data-state': 'hidden' }, header, body);
    const item = {
      def, root, toggle, summarySlot, badgeSlot, body, sep: null, sepTarget: -1,
      handle: null, mounted: false, visible: false, badge: null,
    };
    // The separator sits between a panel and the next one: the previous last
    // panel gets its separator now (never in flow mode).
    const prev = items[items.length - 1];
    items.push(item);
    byId.set(def.id, item);
    if (prev && !flow && !prev.sep) { bindSeparator(prev); element.insertBefore(prev.sep, emptyLine); }
    element.insertBefore(root, emptyLine);
    toggle.addEventListener('click', () => layout.toggleCollapsed(def.id));
    hideBtn?.addEventListener('click', () => layout.set(def.id, 'hidden'));
    return item;
  }

  // --- separators -----------------------------------------------------------
  // One persistent separator after every panel but the last; render() decides
  // which are visible (both neighbours expanded) so panel elements are never
  // detached/reattached (that would reset their scroll positions).
  function bindSeparator(a) {
    const sep = el('div', {
      class: 'panel-sep', role: 'separator', tabindex: '0', 'aria-orientation': 'horizontal',
      'aria-valuemin': '10', 'aria-valuemax': '90', 'aria-valuenow': '50',
    });
    sep.hidden = true;
    a.sep = sep;

    const pair = () => {
      const b = items[a.sepTarget];
      return b ? [a, b] : null;
    };
    const weightsOf = ([x, y]) => [layout.getWeight(x.def.id) ?? 1, layout.getWeight(y.def.id) ?? 1];

    let drag = null;
    sep.addEventListener('pointerdown', (e) => {
      if (e.button != null && e.button !== 0) return;
      const p = pair();
      if (!p) return;
      const [wa, wb] = weightsOf(p);
      drag = {
        startY: e.clientY, wa, wb,
        ha: p[0].root.getBoundingClientRect().height,
        hb: p[1].root.getBoundingClientRect().height,
        p, next: null,
      };
      sep.setPointerCapture?.(e.pointerId);
    });
    sep.addEventListener('pointermove', (e) => {
      if (!drag) return;
      const total = drag.ha + drag.hb;
      if (!(total > 0)) return;
      const min = Math.min(MIN_PANEL_PX, total / 2);
      const nextA = Math.min(total - min, Math.max(min, drag.ha + (e.clientY - drag.startY)));
      const wsum = drag.wa + drag.wb;
      const na = wsum * (nextA / total);
      drag.next = [na, wsum - na];
      // Preview only; the layout (and storage) is written once, on release.
      drag.p[0].root.style.flexGrow = String(drag.next[0]);
      drag.p[1].root.style.flexGrow = String(drag.next[1]);
    });
    const finish = () => {
      if (!drag) return;
      const { p, next } = drag;
      drag = null;
      if (next) {
        layout.setWeight(p[0].def.id, next[0]);
        layout.setWeight(p[1].def.id, next[1]);
      }
    };
    sep.addEventListener('pointerup', finish);
    sep.addEventListener('pointercancel', finish);

    sep.addEventListener('keydown', (e) => {
      if (e.key !== 'ArrowUp' && e.key !== 'ArrowDown') return;
      const p = pair();
      if (!p) return;
      e.preventDefault?.();
      const [wa, wb] = weightsOf(p);
      const wsum = wa + wb;
      const delta = wsum * KEY_STEP_FRACTION * (e.key === 'ArrowUp' ? -1 : 1);
      const na = Math.min(wsum * (1 - MIN_PAIR_FRACTION), Math.max(wsum * MIN_PAIR_FRACTION, wa + delta));
      layout.setWeight(p[0].def.id, na);
      layout.setWeight(p[1].def.id, wsum - na);
    });
  }

  element.append(emptyLine);
  for (const def of defs) addItem(def);

  // --- mounting ---------------------------------------------------------------
  function mountBody(item) {
    try {
      item.handle = item.def.mount?.(item.body) ?? null;
    } catch (err) {
      item.handle = null;
      console.error(`panel ${item.def.id}: mount failed`, err);
      replace(item.body, el('p', { class: 'muted small' }, 'This panel failed to load.'));
    }
    item.mounted = true;
  }

  function unmountBody(item) {
    try { item.handle?.unmount?.(); } catch (err) { console.error(`panel ${item.def.id}: unmount failed`, err); }
    item.handle = null;
    item.mounted = false;
    clear(item.body);
  }

  function callHook(item, name) {
    try { item.handle?.[name]?.(); } catch (err) { console.error(`panel ${item.def.id}: ${name} failed`, err); }
  }

  // --- rendering ----------------------------------------------------------------
  // What is drawn: the layout's state, except that a noHide panel is never
  // hidden — it is drawn collapsed (layout.solo() of another panel stores
  // 'hidden' for it, and the layout is not ours to change).
  function drawnState(item) {
    const state = layout.get(item.def.id) ?? 'hidden';
    return state === 'hidden' && item.def.noHide ? 'collapsed' : state;
  }

  function stateLabel(item) {
    const state = drawnState(item);
    const spoken = badgeSpoken(item.badge);
    return `${item.def.title ?? item.def.id}: ${state}${spoken ? `, ${spoken}` : ''}`;
  }

  function paintBadge(item) {
    if (item.badge) replace(item.badgeSlot, badgeNode(item.badge));
    else clear(item.badgeSlot);
    for (const tb of toolbars) {
      const entry = tb.buttons.get(item.def.id);
      if (!entry) continue;
      if (item.badge) replace(entry.badgeSlot, badgeNode(item.badge));
      else clear(entry.badgeSlot);
      entry.btn.setAttribute('aria-label', stateLabel(item));
    }
  }

  function render() {
    let anyShown = false;
    for (const item of items) {
      const id = item.def.id;
      const state = drawnState(item);
      const expanded = state === 'expanded';
      if (state !== 'hidden') anyShown = true;
      item.root.dataset.state = state;
      // Only an expanded panel carries its weight: an inline flex-grow would
      // override the CSS `flex: 0 0 auto` of a collapsed panel and stretch it.
      // A flow host never shares a height, so it writes none.
      // A fit panel takes no weight: its height is its content, capped by paintShares().
      item.root.style.flexGrow = expanded && !flow ? (item.def.fit === true ? '0' : String(layout.getWeight(id) ?? 1)) : '';
      item.toggle.setAttribute('aria-expanded', expanded ? 'true' : 'false');
      if (item.def.summaryCollapsedOnly) item.summarySlot.hidden = state !== 'collapsed';

      const wasVisible = item.visible;
      item.visible = expanded;
      if (item.def.keepMounted) {
        if (expanded) {
          const first = !item.mounted;
          if (first) mountBody(item);
          item.body.hidden = false;
          if (!first && !wasVisible) callHook(item, 'onShown');
        } else {
          item.body.hidden = true;
          if (wasVisible) callHook(item, 'onHidden');
        }
      } else if (expanded) {
        if (!item.mounted) mountBody(item);
        item.body.hidden = false;
      } else {
        if (item.mounted) unmountBody(item);
        item.body.hidden = true;
      }
    }

    // Separators: after panel i, shown when i and the next non-hidden panel
    // are both expanded.
    items.forEach((item, i) => {
      if (!item.sep) return;
      let target = -1;
      for (let j = i + 1; j < items.length; j++) {
        if (drawnState(items[j]) !== 'hidden') { target = j; break; }
      }
      // A separator beside a fit panel is not drawn: nothing can resize that panel.
      const show = !flow && target !== -1 && drawnState(item) === 'expanded' && drawnState(items[target]) === 'expanded'
        && item.def.fit !== true && items[target].def.fit !== true;
      item.sepTarget = show ? target : -1;
      item.sep.hidden = !show;
      if (show) {
        const b = items[target];
        const wa = layout.getWeight(item.def.id) ?? 1;
        const wb = layout.getWeight(b.def.id) ?? 1;
        item.sep.setAttribute('aria-valuenow', String(Math.round((100 * wa) / (wa + wb))));
        item.sep.setAttribute('aria-label', `Resize ${item.def.title ?? item.def.id} and ${b.def.title ?? b.def.id}`);
      }
    });

    emptyLine.hidden = anyShown || items.length === 0;
    paintShares();

    for (const item of items) {
      for (const tb of toolbars) {
        const entry = tb.buttons.get(item.def.id);
        if (!entry) continue;
        entry.btn.setAttribute('aria-pressed', isPressed(layout.get(item.def.id)) ? 'true' : 'false');
        entry.btn.setAttribute('aria-label', stateLabel(item));
        entry.btn.dataset.state = layout.get(item.def.id);
      }
    }
  }

  // The share a fit panel would have had: its weight over the weights of every
  // expanded panel, of the host's height. Written as max-height (a fit panel
  // with no measurable host, e.g. not in the DOM yet, gets none: its content).
  function paintShares() {
    const hostH = !flow && typeof element.getBoundingClientRect === 'function'
      ? element.getBoundingClientRect().height : 0;
    let total = 0;
    for (const item of items) if (drawnState(item) === 'expanded') total += layout.getWeight(item.def.id) ?? 1;
    for (const item of items) {
      const fit = item.def.fit === true && drawnState(item) === 'expanded' && hostH > 0 && total > 0;
      const share = fit ? `${(hostH * (layout.getWeight(item.def.id) ?? 1)) / total}px` : '';
      if (item.root.style.maxHeight !== share) item.root.style.maxHeight = share;
    }
  }

  // --- toolbar --------------------------------------------------------------------
  function toolbar({ orientation = 'horizontal' } = {}) {
    const vertical = orientation === 'vertical';
    const buttons = new Map();
    const order = [];
    const node = el('div', {
      class: `panel-toolbar panel-toolbar-${vertical ? 'vertical' : 'horizontal'}`,
      role: 'toolbar', 'aria-label': 'Panels', 'aria-orientation': vertical ? 'vertical' : 'horizontal',
    });
    const prevKey = vertical ? 'ArrowUp' : 'ArrowLeft';
    const nextKey = vertical ? 'ArrowDown' : 'ArrowRight';

    function focusIndex(i) {
      const n = order.length;
      if (!n) return;
      const idx = ((i % n) + n) % n;
      order.forEach((id, k) => buttons.get(id).btn.setAttribute('tabindex', k === idx ? '0' : '-1'));
      buttons.get(order[idx]).btn.focus();
    }

    function addButton(item) {
      const badgeSlot = el('span', { class: 'panel-badge-slot' });
      const glyph = iconFor(item.def.icon) ?? el('span', { class: 'panel-toolbar-initial', 'aria-hidden': 'true' }, String(item.def.title ?? item.def.id).charAt(0).toUpperCase());
      const btn = el('button', {
        class: 'panel-toolbar-btn', type: 'button', title: item.def.title ?? item.def.id,
        'aria-pressed': 'false', tabindex: order.length === 0 ? '0' : '-1', 'data-panel-id': item.def.id,
      }, glyph, el('span', { class: 'panel-toolbar-label' }, item.def.title ?? item.def.id), badgeSlot);
      btn.addEventListener('click', (e) => {
        if (e.altKey) layout.solo(item.def.id);
        else layout.toggleShown(item.def.id);
      });
      btn.addEventListener('focus', () => {
        for (const id of order) buttons.get(id).btn.setAttribute('tabindex', id === item.def.id ? '0' : '-1');
      });
      btn.addEventListener('keydown', (e) => {
        const at = order.indexOf(item.def.id);
        let to = null;
        if (e.key === prevKey) to = at - 1;
        else if (e.key === nextKey) to = at + 1;
        else if (e.key === 'Home') to = 0;
        else if (e.key === 'End') to = order.length - 1;
        if (to == null) return;
        e.preventDefault?.();
        focusIndex(to);
      });
      buttons.set(item.def.id, { btn, badgeSlot });
      order.push(item.def.id);
      node.append(btn);
    }

    // Keeps the roving tabindex valid: exactly one button is tabbable.
    function removeButton(id) {
      const entry = buttons.get(id);
      if (!entry) return;
      entry.btn.remove();
      buttons.delete(id);
      order.splice(order.indexOf(id), 1);
      if (order.length && !order.some((o) => buttons.get(o).btn.getAttribute('tabindex') === '0')) {
        buttons.get(order[0]).btn.setAttribute('tabindex', '0');
      }
    }

    items.filter((item) => !item.def.noHide).forEach(addButton);

    const tb = { node, buttons, addButton, removeButton };
    toolbars.push(tb);
    for (const item of items) if (item.badge) paintBadge(item);
    render();
    return node;
  }

  const unsubscribe = layout.subscribe(render);

  // Accordion rule below 600px of host height: the host owns the observer, the
  // layout owns the rule. A flow host has no fixed height, so it has none.
  let observer = null;
  if (!flow && typeof ResizeObserver !== 'undefined') {
    observer = new ResizeObserver((entries) => {
      const h = entries[entries.length - 1]?.contentRect?.height;
      if (typeof h === 'number' && h > 0) layout.setAccordion(h < ACCORDION_BELOW_PX);
      paintShares();
    });
    observer.observe(element);
  }

  render();

  function setBadge(id, b) {
    const item = byId.get(id);
    if (!item) return;
    item.badge = b ?? null;
    paintBadge(item);
  }

  function setSummary(id, content) {
    const item = byId.get(id);
    if (!item) return;
    if (content == null || content === '') clear(item.summarySlot);
    else replace(item.summarySlot, content);
  }

  // Adds a panel at the end (and a button to every toolbar). Returns false for a
  // missing / duplicate id. The layout needs the id too (layout.ensure).
  function addPanel(def) {
    const item = addItem(def);
    if (!item) return false;
    if (!item.def.noHide) for (const tb of toolbars) tb.addButton(item);
    render();
    return true;
  }

  // Removes a panel: its body is unmounted, its element, separator and toolbar
  // buttons go. The layout keeps the stored state (layout.forget).
  function removePanel(id) {
    const item = byId.get(id);
    if (!item) return false;
    if (item.mounted) unmountBody(item);
    const at = items.indexOf(item);
    items.splice(at, 1);
    byId.delete(id);
    item.root.remove();
    item.sep?.remove();
    // The separator invariant: one after every panel but the last.
    if (at === items.length && items.length) {
      const last = items[items.length - 1];
      last.sep?.remove();
      last.sep = null;
      last.sepTarget = -1;
    }
    for (const tb of toolbars) tb.removeButton(id);
    render();
    return true;
  }

  function destroy() {
    unsubscribe();
    observer?.disconnect();
    for (const item of items) if (item.mounted) unmountBody(item);
    element.remove();
  }

  return { element, setBadge, setSummary, toolbar, addPanel, removePanel, destroy };
}
