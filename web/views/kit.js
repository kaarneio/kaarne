// SPDX-License-Identifier: AGPL-3.0-or-later
// web/views/kit.js — the #/kit component gallery. This is a VIEW, not part
// of the kit itself: it imports web/ui/* the same way any future migrated
// view will, proving the "views import the kit, not the reverse" direction
// actually holds. Nothing here talks to the API — every
// example below is static, in-memory data; this page exists to look at,
// not to exercise a real workflow (the real pages do that against real endpoints).
//
// Reachable by direct URL only for now (no sidebar entry) — it's the
// review surface, not a destination end users need signposted yet.

import { el, replace, icon, priorityChip, badge, notice } from '../dom.js';
import { ApiError } from '../api.js';
import { card, cardGrid, statTile, stateCard } from '../ui/card.js';
import { pageHeader, toolbar, section, panelPage, headedPanel, PAGE_WIDE_FROM_PX, PAGE_STACKS_MIN_PX } from '../ui/page.js';
import { loading, emptyState, errorNotice } from '../ui/states.js';
import { dataTable, pager, keyedList } from '../ui/list.js';
import { form, field, slugField, createCard, editableCard } from '../ui/form.js';
import { confirm, modal, toast } from '../ui/dialog.js';
import { pref, seenMap } from '../ui/prefs.js';
import { chip, askAIBadge, questionChip } from '../ui/chips.js';
import { bars, donut, sparkline } from '../ui/chart.js';
import { staleCard } from '../ui/staleCard.js';
import { bezierPath, layoutLayers, bindPanZoom, graphCanvas } from '../ui/graph.js';
import { planCard, memoryCard, planStatusBadge } from './workShared.js';
import { createPanelLayout } from '../ui/panelLayout.js';
import { panelHost } from '../ui/panels.js';
import { getAppearance, onAppearanceChange } from '../ui/appearance.js';
import { addFilterRow } from './workPagePanels.js';
import { rowGroup, rowCard } from '../ui/rowCard.js';
import { glance } from '../ui/glance.js';
import { marks } from './workMarks.js';

// --- states section ----------------------------------------------------------

function statesSection() {
  return section('States',
    el('div', { class: 'kit-swatch-row' },
      el('div', {}, el('p', { class: 'kit-group-label' }, 'loading()'), loading()),
    ),
    el('div', { class: 'kit-swatch-row' },
      el('div', {}, el('p', { class: 'kit-group-label' }, 'emptyState()'),
        emptyState({ icon: 'flag', text: 'No plans match this filter.', action: el('button', { class: 'btn btn-primary', type: 'button' }, '+ New plan') })),
    ),
    el('div', { class: 'kit-swatch-row' },
      el('div', {}, el('p', { class: 'kit-group-label' }, 'errorNotice() — ApiError'),
        errorNotice(new ApiError(404, 'not_found', 'No project #7.'))),
      el('div', {}, el('p', { class: 'kit-group-label' }, 'errorNotice() — network'),
        errorNotice(new TypeError('Failed to fetch'))),
    ));
}

// --- card section -------------------------------------------------------------

function cardsSection() {
  const tile = card({
    icon: 'flag', title: 'Tile', variant: 'tile',
    chips: [chip('active', { tone: 'good' })],
    body: el('p', { class: 'muted' }, 'Compact, grid-friendly — group-card\'s old role.'),
  });
  const row = card({
    title: 'Row', variant: 'row',
    chips: [chip('priority: high', { tone: 'critical' })],
    body: el('span', { class: 'muted' }, 'A single flat list line.'),
  });
  const node = card({
    icon: 'hub', title: 'Node', variant: 'node',
    chips: [questionChip(3)],
    actions: [el('button', { class: 'btn btn-small', type: 'button' }, 'Open in tab')],
    body: el('p', {}, 'The default full card — everything else builds on this shape.'),
    foot: el('span', {}, 'updated just now'),
  });
  const dangerCard = card({
    title: 'Delete this workspace?', variant: 'danger',
    body: el('p', {}, 'Detaches its projects, removes its memberships, and unbinds its memories.'),
    actions: [el('button', { class: 'btn btn-danger btn-small', type: 'button' }, 'Delete')],
  });
  const clickable = card({
    title: 'Clickable card', variant: 'node',
    body: el('p', { class: 'muted' }, 'The whole card navigates; a real inner link or button still wins.'),
    onClick: () => toast('Card clicked (would navigate).', { kind: 'info' }),
  });
  const linked = card({ title: 'Link card', variant: 'node', href: '#/kit', body: el('p', { class: 'muted' }, 'A real <a> — middle-click and copy-link both work.') });

  return section('Cards',
    el('p', { class: 'kit-group-label' }, 'variants: tile / row / node / danger, plus click and href cards'),
    cardGrid([tile, row, node, dangerCard, clickable, linked]));
}

// --- card families section ----------------------------------------------------
//
// Every card family, now on the kit's card() —
// plan-card (workShared.js's own consolidated planCard(), used by
// workPlans.js's board and goalDetail.js's member/partial cards alike),
// memory-card (workShared.js's memoryCard()), group-card (groupOverview.js,
// now the 'tile' variant) and stat-tile (dom.js's old bare div, now
// ui/card.js's own statTile()) — plus the two families
// justifiably staying custom instead of forcing a fit: atlas-node-card
// (atlas.js's renderCard(), WebGL-selection-driven — see that file's own
// comment) and resume-panel (orchestratorResume.js, already a plain
// message + one action — see that file's own comment). Static example data
// only, same as the rest of this gallery — nothing here talks to the API.

const SAMPLE_PLAN = {
  plan_id: 'sample-plan', title: 'Sample plan card', status: 'active', importance: 2,
  summary: 'Whatever this planCard() call passes in as tags/meter/metaLines — this is the ONE implementation workPlans.js\'s board and goalDetail.js\'s member/partial cards all call now.',
  open_question_count: 2,
};

const SAMPLE_MEMORY_LINK = {
  relation: 'produced',
  target_label: 'Sample memory card',
  target_memory: {
    scope: 'decision', importance: 2, visibility: 'workspace',
    body: 'memoryCard() migrated onto card() — this body renders through renderMarkdown(), same untrusted-input path as everywhere else.',
    author: 'kaarne', createdAt: new Date().toISOString(),
  },
};

function cardFamiliesSection() {
  const planExample = planCard(SAMPLE_PLAN, {
    statusChip: planStatusBadge(SAMPLE_PLAN.status),
    tags: [priorityChip(SAMPLE_PLAN.importance)],
    meter: el('span', { class: 'muted' }, 'not decomposed'),
  });
  const groupTileExample = card({
    variant: 'tile', title: 'Group card (now a tile)', href: '#/kit',
    body: el('div', { class: 'muted' }, 'groupOverview.js\'s children, migrated onto card()\'s own tile variant.'),
  });
  const statExample = statTile('Sample stat', '42', 'dom.js\'s old bare div, now ui/card.js\'s own tile', 'flag');

  return section('Card families',
    el('p', { class: 'kit-group-label' }, 'plan-card — workShared.js\'s planCard(), one implementation for workPlans.js\'s board and goalDetail.js\'s member/partial cards'),
    el('div', { class: 'plan-cards' }, planExample),
    el('p', { class: 'kit-group-label spacer-top' }, 'memory-card — workShared.js\'s memoryCard()'),
    memoryCard(SAMPLE_MEMORY_LINK),
    el('p', { class: 'kit-group-label spacer-top' }, 'group-card → card()\'s own \'tile\' variant, and stat-tile → ui/card.js\'s statTile()'),
    cardGrid([groupTileExample, statExample]),
    el('p', { class: 'kit-group-label spacer-top' }, 'Justified exceptions — left custom, not converted'),
    el('ul', {},
      el('li', {}, el('strong', {}, 'atlas-node-card'), ' (atlas.js) — WebGL-selection-driven head/body layout the kit\'s fixed slots don\'t fit; see that file\'s own comment.'),
      el('li', {}, el('strong', {}, 'resume-panel'), ' (orchestratorResume.js) — already a plain message + one action; the reference pattern for "simple enough to stay bespoke," not an oversight.')));
}

// --- list section --------------------------------------------------------------

const SAMPLE_ROWS = [
  { id: 'p1', title: 'One Dashboard', status: 'active', importance: 2 },
  { id: 'p2', title: 'The Board That Pops', status: 'draft', importance: 1 },
  { id: 'p3', title: 'Agent sessions', status: 'active', importance: 3 },
];

function listSection() {
  const columns = [
    { label: 'Title', render: (r) => r.title },
    { label: 'Status', render: (r) => chip(r.status, { tone: r.status === 'active' ? 'good' : 'neutral' }) },
    { label: 'Importance', render: (r) => chip(String(r.importance), { tone: r.importance >= 3 ? 'critical' : r.importance === 2 ? 'warning' : 'neutral' }) },
  ];
  const table = dataTable({ columns, rows: SAMPLE_ROWS });

  // pager() demo — a small local page over the same 3 sample rows, no
  // server involved; goToPage just re-slices what's already in memory.
  const pagerHost = el('div', {});
  const pagerBody = el('div', {});
  let page = 1;
  const pageSize = 2;
  function drawPage() {
    const slice = SAMPLE_ROWS.slice((page - 1) * pageSize, page * pageSize);
    replace(pagerBody, dataTable({ columns, rows: slice }));
    replace(pagerHost, pager(page, page * pageSize < SAMPLE_ROWS.length, (n) => { page = n; drawPage(); }));
  }
  drawPage();

  // keyedList() demo — insert-at-top / update-in-place / remove, driven by
  // three buttons rather than a real create/edit form (form.js's own
  // createCard/editableCard get their own dedicated section below).
  const listHost = el('div', {});
  const list = keyedList(listHost, {
    key: (item) => item.id,
    renderItem: (item) => el('div', { class: 'card ui-card-row' }, el('span', {}, item.title), el('span', { class: 'muted' }, ' — ', item.note)),
    emptyText: 'No items — click "Insert at top" to add one.',
  });
  let seq = 0;
  const insertBtn = el('button', { class: 'btn btn-small', type: 'button' }, 'Insert at top');
  const updateBtn = el('button', { class: 'btn btn-small', type: 'button' }, 'Update item 1');
  const removeBtn = el('button', { class: 'btn btn-small', type: 'button' }, 'Remove item 1');
  insertBtn.addEventListener('click', () => { seq += 1; list.upsert({ id: `k${seq}`, title: `Item ${seq}`, note: 'inserted' }, true); });
  updateBtn.addEventListener('click', () => list.upsert({ id: 'k1', title: 'Item 1', note: 'updated in place' }));
  removeBtn.addEventListener('click', () => list.remove('k1'));

  return section('List',
    el('p', { class: 'kit-group-label' }, 'dataTable()'), table,
    el('p', { class: 'kit-group-label' }, 'pager() (2 rows/page)'), pagerBody, pagerHost,
    el('p', { class: 'kit-group-label' }, 'keyedList() — patch by key'),
    el('div', { class: 'form-row' }, insertBtn, updateBtn, removeBtn),
    listHost);
}

// --- form section ---------------------------------------------------------------

function formSection() {
  const { input: slugInput, validate } = slugField({ placeholder: 'game-projects', ariaLabel: 'slug' });
  const slugMsg = el('div', {});
  const slugForm = form(
    [field('Slug', slugInput, { help: 'lowercase letters, digits and hyphens' }),
      el('button', { class: 'btn btn-small', type: 'submit' }, 'Validate')],
    {
      onSubmit: () => {
        const v = validate();
        replace(slugMsg, v
          ? el('p', { class: 'muted' }, `Valid: `, el('span', { class: 'mono' }, v))
          : errorNotice(new Error('Slug must be lowercase letters, digits and hyphens.')));
      },
    });

  const createCardDemo = createCard({
    title: '+ New plan',
    fields: [field('Title', el('input', { type: 'text', placeholder: 'Plan title' }))],
    onCancel: () => toast('Cancelled.', { kind: 'neutral', duration: 2000 }),
    onSubmit: () => new Promise((resolve, reject) => {
      setTimeout(() => (Math.random() > 0.3 ? (toast('Plan created.', { kind: 'good' }), resolve()) : reject(new Error('Simulated failure — try again.'))), 400);
    }),
  });

  const editable = editableCard({
    renderView: (edit) => [
      el('div', { class: 'card-header-row' }, el('h2', {}, 'Freshness sweep'), el('button', { class: 'btn btn-small', type: 'button', onclick: edit }, 'Edit')),
      el('p', {}, 'A read-only view — click Edit to flip this card in place.'),
    ],
    renderEdit: (cancel) => {
      const titleInput = el('input', { type: 'text', value: 'Freshness sweep' });
      return [
        el('h2', {}, 'Edit'),
        field('Title', titleInput),
        el('div', { class: 'form-row' },
          el('button', { class: 'btn btn-primary', type: 'button', onclick: cancel }, 'Save'),
          el('button', { class: 'btn', type: 'button', onclick: cancel }, 'Cancel')),
      ];
    },
  });

  return section('Form',
    el('p', { class: 'kit-group-label' }, 'field() + slugField()'),
    el('div', { class: 'card' }, slugForm, slugMsg),
    el('p', { class: 'kit-group-label' }, 'createCard() — "+ New" slide-in (submit fails ~30% of the time, on purpose)'),
    createCardDemo,
    el('p', { class: 'kit-group-label' }, 'editableCard() — in-place view/edit flip'),
    editable);
}

// --- dialog section ---------------------------------------------------------------

function dialogSection() {
  const confirmBtn = el('button', { class: 'btn', type: 'button' }, 'confirm()');
  confirmBtn.addEventListener('click', async () => {
    const ok = await confirm({ title: 'Discard changes?', body: 'Anything typed in this form will be lost.', confirmLabel: 'Discard' });
    toast(ok ? 'Confirmed.' : 'Cancelled.', { kind: ok ? 'good' : 'neutral', duration: 2000 });
  });

  const dangerConfirmBtn = el('button', { class: 'btn btn-danger', type: 'button' }, 'confirm() — danger + type-to-confirm');
  dangerConfirmBtn.addEventListener('click', async () => {
    const ok = await confirm({
      title: 'Delete workspace "game-projects"?',
      body: 'This cannot be undone.',
      confirmLabel: 'Delete this workspace',
      danger: true,
      typeToConfirm: 'game-projects',
    });
    toast(ok ? 'Deleted (simulated).' : 'Cancelled.', { kind: ok ? 'critical' : 'neutral', duration: 2000 });
  });

  const modalBtn = el('button', { class: 'btn', type: 'button' }, 'modal()');
  modalBtn.addEventListener('click', () => {
    modal('Plain modal', el('p', {}, 'Focus is trapped inside this dialog — try Tab. Escape or the backdrop closes it and returns focus to the button that opened it.'));
  });

  const toastRow = el('div', { class: 'form-row' },
    ...['good', 'warning', 'critical', 'info', 'neutral'].map((kind) =>
      el('button', {
        class: 'btn btn-small', type: 'button',
        onclick: () => toast(`This is a "${kind}" toast.`, { kind }),
      }, `toast(${kind})`)));

  return section('Dialog',
    el('div', { class: 'form-row' }, confirmBtn, dangerConfirmBtn, modalBtn),
    el('p', { class: 'kit-group-label' }, 'toast() — one per kind, auto-dismisses after 4s'),
    toastRow);
}

// --- chips section ---------------------------------------------------------------

function chipsSection() {
  const asked = el('div', {});
  const askBtn = askAIBadge((errorSlot) => {
    setTimeout(() => { replace(asked, el('p', { class: 'muted small' }, 'Chat opened (simulated).')); }, 300);
  });

  return section('Chips',
    el('div', { class: 'chip-row' },
      chip('good', { tone: 'good' }), chip('warning', { tone: 'warning' }),
      chip('critical', { tone: 'critical' }), chip('info', { tone: 'info' }), chip('neutral', { tone: 'neutral' })),
    el('p', { class: 'kit-group-label spacer-top' }, 'askAIBadge()'), askBtn, asked,
    el('p', { class: 'kit-group-label spacer-top' }, 'questionChip()'),
    el('div', { class: 'chip-row' }, questionChip(3), questionChip(0) ?? el('span', { class: 'muted' }, '(0 renders nothing)')));
}

// --- prefs demo (pref()/seenMap() have no visible chrome of their own —
// panelPrefs() is exercised structurally by rightRail.js's own idiom, not
// duplicated here — this just proves the primitives round-trip). ------------

function prefsSection() {
  const demoPref = pref('kaarne.kit.demo');
  const demoSeen = seenMap('kaarne.kit.demo.seen');
  const out = el('p', { class: 'muted' });
  function draw() {
    replace(out, `pref value: ${demoPref.get() ?? '(unset)'} · demo item unread: ${demoSeen.isUnread('x', String(Date.now()))}`);
  }
  const setBtn = el('button', { class: 'btn btn-small', type: 'button', onclick: () => { demoPref.set(String(Date.now())); draw(); } }, 'pref.set(now)');
  const seeBtn = el('button', { class: 'btn btn-small', type: 'button', onclick: () => { demoSeen.markSeen('x', String(Date.now())); draw(); } }, 'seenMap.markSeen("x")');
  draw();
  return section('Prefs', el('div', { class: 'form-row' }, setBtn, seeBtn), out);
}

// --- panels section -----------------------------------------------------------

// One layout + host, driven by BOTH toolbar orientations (they
// stay in sync). Layout persists in localStorage under the key below —
// reload the page and it comes back.
function panelsSection() {
  const layout = createPanelLayout({
    storageKey: 'kaarne.kit.panels',
    panels: [
      { id: 'notes', defaultState: 'expanded', defaultWeight: 1 },
      { id: 'counter', defaultState: 'expanded', defaultWeight: 1 },
      { id: 'alerts', defaultState: 'collapsed', defaultWeight: 1 },
    ],
  });
  let mounts = 0;
  const host = panelHost(layout, [
    {
      id: 'notes', title: 'Notes', icon: 'code', keepMounted: true,
      mount(body) {
        body.append(el('p', { class: 'muted small' }, 'keepMounted: type here, hide the panel, show it again — the text stays.'),
          el('textarea', { rows: '3', 'aria-label': 'Scratch notes' }));
        return {};
      },
    },
    {
      id: 'counter', title: 'Counter', icon: 'flag',
      mount(body) {
        mounts += 1;
        body.append(el('p', {}, `Mounted ${mounts} time(s) — collapse or hide this panel and expand it again: it remounts.`));
        return { unmount() { /* nothing to release */ } };
      },
    },
    {
      id: 'alerts', title: 'Alerts', icon: 'hub', keepMounted: true,
      mount(body) {
        const raise = el('button', { class: 'btn btn-small', type: 'button', onclick: () => host.setBadge('alerts', { tone: 'warning', count: 3, pulse: true, label: 'waiting' }) }, 'Raise badge');
        const clearBtn = el('button', { class: 'btn btn-small', type: 'button', onclick: () => host.setBadge('alerts', null) }, 'Clear badge');
        body.append(el('p', { class: 'muted small' }, 'A badge never changes the layout — it only shows on the header and the toolbar button.'), el('div', { class: 'form-row' }, raise, clearBtn));
        return {};
      },
    },
  ]);
  host.setSummary('notes', 'a scratch pad');
  host.setSummary('counter', 'remounts on expand');
  return section('Panels',
    el('p', { class: 'muted small' }, 'Header chevron = collapse/expand, × = hide; toolbar click = show/hide, Alt+click = solo/restore; drag a separator or focus it and use ↑/↓.'),
    el('div', { class: 'kit-panels-demo' },
      host.toolbar({ orientation: 'horizontal' }),
      el('div', { class: 'kit-panels-demo-row' },
        host.toolbar({ orientation: 'vertical' }),
        host.element)),
    flowPanelsDemo(),
    gridPanelsDemo());
}

// flow mode — panels as tall as their content, no separators, the
// page scrolls (not the kit).
function flowPanelsDemo() {
  const layout = createPanelLayout({
    storageKey: 'kaarne.kit.panels.flow',
    panels: [
      { id: 'one', defaultState: 'expanded' },
      { id: 'two', defaultState: 'expanded' },
      { id: 'three', defaultState: 'collapsed' },
    ],
  });
  const lines = (n, what) => (body) => {
    for (let i = 1; i <= n; i += 1) body.append(el('p', { class: 'small' }, `${what} line ${i}`));
    return {};
  };
  const host = panelHost(layout, [
    { id: 'one', title: 'Flow one', mount: lines(3, 'short') },
    { id: 'two', title: 'Flow two', mount: lines(9, 'taller') },
    { id: 'three', title: 'Flow three', mount: lines(5, 'collapsed-first') },
  ], { flow: true });
  return section('Panels — flow mode',
    el('p', { class: 'muted small' }, 'flow: true — each expanded panel is as tall as its content; no separators, no height sharing.'),
    el('div', { class: 'kit-panels-flow' }, host.toolbar(), host.element));
}

// A grid host with a changing set. Add / Remove drive
// layout.ensure + host.addPanel and host.removePanel + layout.forget; a hidden
// panel that is removed and added again comes back hidden (its stored state is
// kept), and survives a reload the same way.
function gridPanelsDemo() {
  const layout = createPanelLayout({ storageKey: 'kaarne.kit.panels.grid', panels: [] });
  const live = [];
  const defFor = (id) => ({
    id, title: `Lane ${id.slice(5)}`,
    mount(body) {
      body.append(el('p', { class: 'small' }, `Panel ${id} — hide it, reload, add it again: it stays hidden.`));
      return {};
    },
  });
  const host = panelHost(layout, [], { flow: true });
  host.element.classList.add('panel-host-grid');
  const tb = host.toolbar();
  const addOne = () => {
    let n = 1;
    while (live.includes(`lane-${n}`)) n += 1;
    const id = `lane-${n}`;
    layout.ensure(id, { defaultState: 'expanded' });
    host.addPanel(defFor(id));
    live.push(id);
  };
  const removeOne = () => {
    const id = live.pop();
    if (!id) return;
    host.removePanel(id);
    layout.forget(id);
  };
  const oneColumn = el('button', { class: 'btn btn-small', type: 'button', 'aria-pressed': 'false' }, 'One column');
  oneColumn.addEventListener('click', () => {
    const on = host.element.classList.toggle('panel-host-grid');
    oneColumn.setAttribute('aria-pressed', on ? 'false' : 'true');
  });
  addOne();
  addOne();
  return section('Panels — grid + dynamic set',
    el('p', { class: 'muted small' }, 'flow + panel-host-grid: columns, auto-fit from 250px. Add / Remove change the set at runtime.'),
    el('div', { class: 'form-row' },
      el('button', { class: 'btn btn-small', type: 'button', onclick: addOne }, 'Add panel'),
      el('button', { class: 'btn btn-small', type: 'button', onclick: removeOne }, 'Remove panel'),
      oneColumn),
    el('div', { class: 'kit-panels-flow' }, tb, host.element));
}

// The state card in its five states, and the two new panel header
// options. Flat cards (no shadow); the glow is only on needs-you and working.
function stateCardsSection() {
  const chips = (...labels) => labels.map((l) => chip(l, { tone: 'neutral' }));
  const cards = [
    stateCard({ state: 'needs-you', title: 'Overseer B — card kit', meta: '2m', chips: chips('needs you · 1 question', 'worker'), line: 'mcp__kaarne__work — answer the question', onClick: () => toast('needs-you card clicked', { kind: 'info' }) }),
    stateCard({ state: 'working', title: 'Implementer — stateCard', meta: '14m', chips: chips('implementer', 'in Edit for 8s'), line: 'web/ui/card.js', href: '#/kit' }),
    stateCard({ state: 'done', title: 'Verifier — gate job', meta: '1h', chips: chips('verifier'), line: 'verdict green · 3 doctest lines' }),
    stateCard({ state: 'failed', title: 'Reviewer — killed', meta: '3h', chips: chips('reviewer'), line: 'exit code 1' }),
    stateCard({ state: 'idle', title: 'Scribe — waiting for work', meta: '1d', chips: chips('resumable') }),
    stateCard({ state: 'working', title: 'The selected card', chips: chips('selected: true'), selected: true, line: 'outline + aria-current' }),
    stateCard({ state: 'working', title: 'With a foot (a Lanes worker)', chips: chips('implementer', 'in Bash for 1m'), line: 'node --test web/card.test.mjs', foot: '12 turns · 48 calls · 3 files · 2 minutes ago', href: '#/kit' }),
  ];
  const mk = (id, more) => ({
    id, title: id, mount(body) { body.append(el('p', { class: 'small' }, `Body of ${id}.`)); return {}; }, ...more,
  });
  const layout = createPanelLayout({
    storageKey: 'kaarne.kit.panels.t1',
    panels: [
      { id: 'filters', defaultState: 'expanded' },
      { id: 'pinned', defaultState: 'collapsed' },
      { id: 'plain', defaultState: 'expanded' },
    ],
  });
  const host = panelHost(layout, [
    mk('filters', { title: 'With actions', actions: el('button', { class: 'btn btn-small', type: 'button', onclick: () => toast('Panel action clicked — the panel did not toggle.', { kind: 'info' }) }, 'Filter') }),
    mk('pinned', { title: 'noHide + summary when collapsed', noHide: true, summaryCollapsedOnly: true }),
    mk('plain', { title: 'Plain (hide button, toolbar button)' }),
  ], { flow: true });
  host.setSummary('pinned', '4 open · 1 needs you');
  const tb = host.toolbar();
  return section('State card and panel header options',
    el('p', { class: 'muted small' }, 'stateCard(): state edge + dot (the state word is the title of the dot), chips, one mono line, and an optional foot — one small muted line under it (the last card, as a Lanes worker card uses it). Glow only for needs-you and working; flat otherwise. patchStateCard() redraws a card in place, part by part.'),
    el('div', { class: 'kit-statecards' }, cards),
    el('p', { class: 'muted small' }, 'Panels: "With actions" has a control in its header; "noHide" has no × and no toolbar button, and shows its summary only while collapsed. Alt+click a toolbar button to solo: the noHide panel stays drawn (collapsed).'),
    el('div', { class: 'kit-panels-flow' }, tb, host.element));
}

// The three chart primitives with static data. Colours
// are tone names only; flip the theme with the content bar's button to see both.
function chartsSection() {
  const days = Array.from({ length: 14 }, (_, i) => `${i + 1}`);
  const added = [0, 1, 0, 2, 1, 0, 0, 1, 3, 0, 1, 0, 2, 1];
  const finished = [0, 0, 1, 0, 2, 1, 0, 0, 1, 2, 0, 1, 0, 1];
  return section('Charts',
    el('p', { class: 'muted small' }, 'bars(), donut(), sparkline() — pure SVG, colours from :root tokens only (--state-* and the --chart-cat-* set), a legend for two or more series, and a visually-hidden text summary under each picture. Hover a column or an arc for its values.'),
    el('div', { class: 'kit-charts' },
      el('div', {},
        el('p', { class: 'kit-group-label' }, 'bars()'),
        bars({
          label: 'Tasks added and finished per day',
          period: 'in the last 14 days',
          labels: days,
          series: [
            { label: 'added', values: added, tone: 'working' },
            { label: 'finished', values: finished, tone: 'done' },
          ],
        })),
      el('div', {},
        el('p', { class: 'kit-group-label' }, 'donut()'),
        donut([
          { label: 'done', value: 31, tone: 'done' },
          { label: 'in progress', value: 9, tone: 'working' },
          { label: 'needs you', value: 4, tone: 'needs-you' },
          { label: 'failed', value: 2, tone: 'failed' },
          { label: 'pending', value: 14, tone: 'muted' },
        ], { label: 'Tasks by status' })),
      el('div', {},
        el('p', { class: 'kit-group-label' }, 'donut() — categorical, folds past six'),
        donut(Array.from({ length: 8 }, (_, i) => ({ label: `Group ${i + 1}`, value: 9 - i })), { label: 'Sessions by group' })),
      el('div', {},
        el('p', { class: 'kit-group-label' }, 'sparkline()'),
        el('div', { class: 'kit-charts-spark' },
          [
            sparkline([3, 4, 4, 6, 5, 8, 7, 9], { label: 'Open tasks', tone: 'working' }),
            sparkline([9, 8, 8, 6, 7, 4, 3, 2], { label: 'Open questions', tone: 'needs-you' }),
            sparkline([5, 5, 5, 5, 5], { label: 'Flat series' }),
            sparkline([2], { label: 'One point', tone: 'done' }),
          ].map((node, i) => el('div', { class: 'kit-charts-spark-item' }, node,
            el('span', { class: 'muted small' }, ['rising', 'falling', 'flat', 'one point'][i])))))));
}

// The "Going stale" card, not mounted anywhere yet
// (the Work overview mount is still to come). Sample rows are dated relative to
// today so the three tones always show; the snoozes live in an in-memory store,
// not this browser's, and Ask AI is simulated.
// web/ui/graph.js with a static 5-node example — graphCanvas() for the
// viewport/world/edge layer, layoutLayers() for the positions (measured card
// sizes, re-run by a ResizeObserver), bezierPath() for the edges, bindPanZoom()
// for drag / wheel / pinch. Same primitives the Sessions graph is built from.
function graphSection() {
  const NODES = [
    { id: 'root', column: 0, children: ['a', 'b'], title: 'Root', note: 'column 0', stroke: 'var(--state-working)' },
    { id: 'a', column: 1, children: ['c'], title: 'Child A', note: 'column 1', stroke: 'var(--state-working)' },
    { id: 'b', column: 1, children: ['d'], title: 'Child B', note: 'column 1', stroke: 'var(--state-needs-you)', dash: '6 4' },
    { id: 'c', column: 2, children: [], title: 'Leaf C', note: 'column 2', stroke: 'var(--state-working)' },
    { id: 'd', column: 2, children: [], title: 'Leaf D', note: 'column 2', stroke: 'var(--state-needs-you)', dash: '6 4' },
  ];
  const nodesById = new Map();
  for (const spec of NODES) {
    const node = { ...spec, children: [...spec.children] };
    const cardNode = card({ icon: 'hub', title: node.title, body: el('span', { class: 'muted' }, node.note), variant: 'tile' });
    node.el = el('div', { class: `sg-node ${cardNode.className}` }, ...cardNode.childNodes);
    nodesById.set(node.id, node);
  }
  const { viewport, world, edgesSvg, cardsLayer } = graphCanvas();
  viewport.style.height = '260px'; // the board's viewport fills the page; this example is a fixed-height window
  bindPanZoom(viewport, world);
  for (const node of nodesById.values()) cardsLayer.append(node.el);
  const edges = [];
  for (const node of nodesById.values()) {
    for (const cid of node.children) {
      const path = document.createElementNS('http://www.w3.org/2000/svg', 'path');
      edgesSvg.append(path);
      edges.push({ path, parent: node, child: nodesById.get(cid) });
    }
  }
  function relayout() {
    const { width, height } = layoutLayers(nodesById, ['root'], {});
    const w = Math.max(1, Math.round(width));
    const h = Math.max(1, Math.round(height));
    edgesSvg.setAttribute('viewBox', `0 0 ${w} ${h}`);
    edgesSvg.setAttribute('width', String(w));
    edgesSvg.setAttribute('height', String(h));
    cardsLayer.style.width = `${w}px`;
    cardsLayer.style.height = `${h}px`;
    for (const n of nodesById.values()) { n.el.style.left = `${n.x}px`; n.el.style.top = `${n.y}px`; }
    for (const { path, parent, child } of edges) {
      path.setAttribute('d', bezierPath(parent.x + parent.el.offsetWidth, parent.y + parent.el.offsetHeight / 2, child.x, child.y + child.el.offsetHeight / 2));
      path.setAttribute('stroke', child.stroke);
      if (child.dash) path.setAttribute('stroke-dasharray', child.dash); else path.removeAttribute('stroke-dasharray');
      path.setAttribute('class', `sg-edge${child.dash ? ' sg-edge-needs-you' : ''}`);
    }
  }
  // Sizes are only measurable once the cards are in the document; a
  // ResizeObserver's first callback fires then, and again on any later change.
  if (typeof ResizeObserver === 'function') {
    const ro = new ResizeObserver(() => relayout());
    for (const n of nodesById.values()) ro.observe(n.el);
  }
  return section('Graph',
    el('p', { class: 'muted small' }, 'graphCanvas(), layoutLayers(), bezierPath(), bindPanZoom() — a column per depth, cards measured then positioned, edges as beziers under the cards. Drag to pan, scroll or pinch to zoom.'),
    viewport);
}

function staleCardSection() {
  const day = 86400000;
  const stamp = (d) => new Date(Date.now() - d * day).toISOString();
  const data = {
    tasks: [
      { task_id: 'k-t1', plan_id: 'p-27a', workspace_id: 'tooling', title: 'Schema v18 migration still half done', status: 'in_progress', updated_at: stamp(62) },
      { task_id: 'k-t2', plan_id: null, workspace_id: 'game-projects', title: 'Blocked on a vendor answer', status: 'blocked', updated_at: stamp(31) },
    ],
    plans: [{ plan_id: 'p-27b', workspace_id: 'tooling', title: 'Work tracking, the dashboard half', status: 'active', updated_at: stamp(17) }],
    questions: [{ question_id: 'k-q1', plan_id: 'p-27b', workspace_id: 'tooling', title: 'Render plan docs inline or link out?', status: 'open', updated_at: stamp(45) }],
  };
  const memory = (() => { const m = new Map(); return { getItem: (k) => (m.has(k) ? m.get(k) : null), setItem: (k, v) => m.set(k, String(v)), removeItem: (k) => m.delete(k) }; })();
  const asked = el('p', { class: 'muted small' }, '');
  const ask = (mention, errorSlot) => {
    setTimeout(() => { replace(asked, `Chat opened for ${mention.kind} ${mention.id} (simulated).`); replace(errorSlot); }, 300);
  };
  return section('Going stale card (not mounted yet)',
    el('p', { class: 'muted small' }, 'staleCard(): open tasks / plans / questions older than the per-person threshold (Settings -> Me, default 14 days), oldest first. The age chip turns warning at 2x and critical at 4x the threshold; Snooze hides an item for 7 days in this browser only.'),
    el('div', { class: 'kit-charts' },
      el('div', {}, el('p', { class: 'kit-group-label' }, 'staleCard() — 14 day threshold'),
        staleCard({ data, days: 14, storage: memory, onAsk: ask }), asked),
      el('div', {}, el('p', { class: 'kit-group-label' }, 'staleCard() — empty state'),
        staleCard({ data: {}, days: 14, storage: memory, onAsk: ask }))));
}

// One demo page on panelPage() — header, sticky toolbar, three
// panels (one in a right-hand "detail" stack). Resize the window or open /
// close the right rail: below 820px of the page's own width it is one column,
// glyph-only toolbar, accordion on. Layout key kaarne.page.kit.layout.v1.
function pageTemplateSection() {
  const lines = (n, what) => (body) => {
    for (let i = 1; i <= n; i += 1) body.append(el('p', { class: 'small' }, `${what} line ${i}`));
    return {};
  };
  const page = panelPage({
    key: 'kit',
    header: { title: 'Demo page', sub: 'panelPage(): header, sticky toolbar, flow panels' },
    panels: [
      { id: 'list', title: 'List', icon: 'flag', mount: lines(4, 'list') },
      { id: 'notes', title: 'Notes', icon: 'code', mount: lines(3, 'notes') },
      { id: 'detail', title: 'Detail', icon: 'hub', mount: lines(8, 'detail') },
    ],
    defaults: { notes: 'collapsed' },
    columns: { detail: ['detail'] },
  });
  page.setSummary('notes', '3 lines');
  page.setBadge('list', { tone: 'info', count: 4, label: 'open' });
  return {
    node: section('Page template',
      el('p', { class: 'muted small' }, 'panelPage(): below 820px of its own width the two stacks join into one column, the toolbar shows glyphs only and the layout turns accordion on — the stored layout is never rewritten by a resize.'),
      el('div', { class: 'kit-page-demo' }, page.element)),
    destroy: () => page.destroy(),
  };
}

// --- Card system v3 ---------
//
// THE reference every later slice is verified against: live kit
// markup inside a panelPage({ v2: true }) root (classes cards-v2 cards-v3), so
// what shows here is exactly what an opted-in page gets from style.css's
// V2-BASE block — nothing in this section is styled on its own. The rule it
// shows: at most one frame above every control in it, and its computed paint
// stays as it is.
//   the ladder   L0 page › L1 panel (transparent, its header a heading) ›
//                package (a card holding cards: transparent) › child card
//                (surface + hairline + corner shadow) › inset (--well) › rows
//   families     toolbar (the page bar, the filter strip) · content · side rail
//   headers      Appearance › Headers: Always ★ | Hidden (data-headers on
//                <html>, key kaarne.content.headers); both drawn side by side on
//                two wrappers that carry data-headers themselves
function cardSystemSection() {
  const glyph = (text, cls = 'muted') => el('span', { class: cls, 'aria-hidden': 'true' }, text);
  const line = (...kids) => el('div', { class: 'row kit-cs-line' }, ...kids);
  const grow = (text) => el('span', { class: 'grow' }, text);
  const label = (text, n = null) => el('h4', {}, text, n != null ? el('span', { class: 'n' }, n) : null);
  const btn = (text, cls = 'btn btn-small') => el('button', { class: cls, type: 'button' }, text);
  const leafCard = (...kids) => el('div', { class: 'card' }, ...kids);

  const checks = () => el('div', { class: 'rows' },
    line(glyph('✓'), grow('doctest · web tests'), badge('good', 'passed')),
    line(glyph('✓'), grow('ff-only merge attested'), chip('7d2e9b4', { dot: false })),
    line(glyph('▸'), grow('build kaarne.exe'), badge('info', 'running')),
    line(glyph('☐'), grow('owner review'), badge('warning', 'waiting')));

  // 1. THE LADDER: this panel is L1; the card below is a PACKAGE (it holds cards), its children are framed.
  const ladder = (body) => {
    body.append(
      el('p', { class: 'muted small' }, 'L0 the page · L1 this panel (transparent, its header a heading) · a PACKAGE (the card holding cards: transparent, borderless, its h2 the heading) · CHILD cards (--surface, a hairline on four sides, the corner shadow) · one INSET in a child (--well, no border, no bar inside) · rows. One frame above any control.'),
      el('div', { class: 'card' },
        el('h2', {}, 'Stage 2 · Build — the package'),
        leafCard(label('Checks', '3 / 4'), checks(),
          el('div', { class: 'chip-row' }, btn('Open'), btn('Descope'))),
        leafCard(label('Board fixtures — a child holding an inset'),
          el('div', { class: 'inset' },
            label('Last turn', '#12'),
            el('div', { class: 'rows' },
              line(glyph('✓'), grow('Edit web/api.js — the board fixture reads the mock lanes'), chip('web/api.js', { dot: false })),
              line(glyph('▸'), grow('node web/boardFixtures.test.mjs'), badge('info', 'running'))),
            notice('warning', 'A notice inside an inset is a glyph line, never a box with a bar.'))),
        stateCard({ state: 'needs-you', title: 'Verify the panel kit', meta: 'Verifier', chips: [badge('warning', 'needs you')], line: 'Keep the old bottom-bar grouping while the board ships?' }),
        stateCard({ state: 'working', title: 'Panel kit', meta: 'Implementer', chips: [badge('info', 'active'), chip('v0.9.3', { dot: false })], line: 'Edit web/ui/panels.js' })));
    return {};
  };

  // 2. LEAF vs PACKAGE, side by side.
  const leafVsPackage = (body) => {
    const leaf = leafCard(
      el('h2', {}, 'A leaf card'),
      el('p', { class: 'muted small' }, 'No card inside: it keeps its surface, hairline and corner shadow. Sections are labelled, not boxed.'),
      label('Table', '3'),
      el('table', {},
        el('thead', {}, el('tr', {}, el('th', {}, 'Job'), el('th', {}, 'State'), el('th', { class: 'num' }, 'Time'))),
        el('tbody', {},
          el('tr', {}, el('td', {}, 'doctest'), el('td', {}, badge('good', 'green')), el('td', { class: 'num' }, '2 min')),
          el('tr', {}, el('td', {}, 'webtest'), el('td', {}, badge('info', 'running')), el('td', { class: 'num' }, '—')),
          el('tr', {}, el('td', {}, 'gate'), el('td', {}, badge('warning', 'queued')), el('td', { class: 'num' }, '—')))),
      label('Notice'),
      notice('info', 'A notice in a card: a quiet --well line, its 3px bar on its own edge, no frame.'),
      el('dl', { class: 'kv' }, el('dt', {}, 'Owner'), el('dd', {}, 'kaarne'), el('dt', {}, 'Base'), el('dd', {}, '75a5f173')));
    const pkg = el('div', { class: 'card' },
      el('h2', {}, 'A package'),
      leafCard(label('Child one'), el('div', { class: 'rows' }, line(grow('framed, shadowed'), badge('good', 'done')))),
      leafCard(label('Child two'), el('div', { class: 'rows' }, line(grow('never holds a card'), btn('Open')))));
    body.append(el('div', { class: 'ui-card-grid' }, el('div', {}, leaf), el('div', {}, pkg)));
    return {};
  };

  // 3. HEADERS — both values, each on a wrapper that carries data-headers (read only inside a cards-v3 root).
  const liveValue = el('strong', {}, getAppearance('headers'));
  const offHeaders = onAppearanceChange((id, value) => { if (id === 'headers') replace(liveValue, value); });
  const staticPanel = (title, summary, state, n) => {
    // a div, not a <section>: panelPage's two-column split moves every <section> under its host into a stack
    const sectionEl = el('div', { class: 'panel', 'data-state': state });
    const toggle = el('button', {
      class: 'panel-header-toggle', type: 'button', 'aria-expanded': state === 'expanded' ? 'true' : 'false',
      onclick: () => {
        const open = sectionEl.getAttribute('data-state') !== 'expanded';
        sectionEl.setAttribute('data-state', open ? 'expanded' : 'collapsed');
        toggle.setAttribute('aria-expanded', open ? 'true' : 'false');
      },
    }, el('span', { class: 'panel-chevron', 'aria-hidden': 'true' }, '▸'), el('span', { class: 'panel-title' }, title));
    sectionEl.append(
      el('div', { class: 'panel-header' }, toggle, el('span', { class: 'panel-summary' }, summary),
        el('span', { class: 'panel-badge-slot' }, el('span', { class: 'panel-badge panel-badge-warning' }, el('span', { class: 'panel-badge-dot' }), String(n)))),
      el('div', { class: 'panel-body' }, leafCard(label('Gate'), checks())));
    return sectionEl;
  };
  const headerDemo = (value, caption) => el('div', { 'data-headers': value },
    el('p', { class: 'kit-group-label' }, caption),
    staticPanel('Release gate', 'passed → open', 'expanded', 1),
    staticPanel('Reviews', '2 approved · 1 requested changes', 'collapsed', 1));
  const headers = (body) => {
    body.append(
      el('p', { class: 'muted small' }, 'Appearance › Headers (this browser): ', liveValue, ' — it styles the headers of every opted-in page, content area only; the side rails, the menu bars and the bottom bar never read it. Below, the two values side by side.'),
      el('div', { class: 'ui-card-grid' },
        headerDemo('always', 'always ★ — every header is the faint strip (background + radius), expanded and collapsed'),
        headerDemo('hidden', 'hidden — a hairline under the header while expanded; the faint strip only while collapsed')));
    return {};
  };

  // 4. INSET (--well) — rare and quiet: no border, no 3px bar inside, a notice in it is a glyph line.
  const inset = (body) => {
    body.append(leafCard(
      el('h2', {}, 'Local Ollama'),
      el('div', { class: 'chip-row' }, chip('Ollama', { dot: false }), chip('agent sessions', { dot: false }), badge('good', 'connected')),
      el('div', { class: 'inset' },
        el('p', { class: 'small' }, 'Ollama 0.12.3 · 2 models; llama3: effective context 4096 tokens (loaded), tool calling supported.'),
        el('div', { class: 'chip-row' }, badge('good', 'probe: ok'), chip('context 4,096 tokens', { dot: false })),
        notice('warning', 'Context 4,096 tokens is below the recommended 32,768 — set OLLAMA_CONTEXT_LENGTH and restart it.'),
        notice('critical', 'One model failed to load.')),
      el('div', { class: 'chip-row' }, btn('Test connection'), btn('Delete', 'btn btn-small btn-danger'))));
    return {};
  };

  // 5. SIDE-RAIL family (the page's own rail, not the window's): one card per panel, rows with hairline separators.
  const rail = (body) => {
    body.append(el('div', { class: 'rail' }, leafCard(label('Needs you', '3'),
      el('div', { class: 'rows' },
        line(glyph('?'), grow('Keep the bottom-bar grouping?'), badge('warning', 'question')),
        line(glyph('!'), grow('Board fixtures idle 2 h'), badge('serious', 'idle')),
        line(glyph('✓'), grow('Verifier attested 5622d9b'), badge('good', 'ready'))))));
    return {};
  };

  // 6. DON'TS — words, not markup: a live "don't" would break the depth the scenario asserts.
  const donts = (body) => {
    body.append(el('ul', { class: 'small' },
      el('li', {}, 'A frame inside a frame inside a frame — no nesting beyond package › child (R4).'),
      el('li', {}, 'A card inside an inset; a 3px state bar inside an inset (R5) — state is a bar on a CARD\'s edge.'),
      el('li', {}, 'A toolbar drawn as a card — filters and tab strips are strips with one hairline rule (rule 9).'),
      el('li', {}, 'Everything transparent — rows never sit naked in a package; a package always holds framed children.'),
      el('li', {}, 'A coloured frame for a state — needs-you is a bar and a glow, never a border colour.'),
      el('li', {}, 'cards-v2 / cards-v3 on html, body, the shell or a chrome node — the classes go on a view root only.')));
    return {};
  };

  const page = panelPage({
    key: 'kit-cards-v3', v2: true,
    panels: [
      { id: 'ladder', title: 'The ladder', icon: 'hub', mount: ladder },
      { id: 'leaf', title: 'Leaf and package', icon: 'flag', mount: leafVsPackage },
      { id: 'headers', title: 'Headers', icon: 'code', mount: headers },
      { id: 'inset', title: 'Inset', icon: 'flag', mount: inset },
      { id: 'rail', title: 'Side rail', icon: 'hub', mount: rail },
      { id: 'donts', title: 'Don\'ts', icon: 'code', mount: donts },
    ],
    columns: { detail: ['rail', 'donts'] },
  });
  page.setSummary('ladder', 'L0 › L1 › package › child › inset › rows');
  page.setSummary('leaf', 'R1 · R2');
  page.setSummary('headers', 'always ★ · hidden');
  page.setSummary('inset', '--well · R5');
  page.setBadge('rail', { tone: 'warning', count: 3, label: 'waiting' });
  addFilterRow(page, card({
    variant: 'node',
    body: el('div', { class: 'chip-row' },
      el('span', { class: 'muted small' }, 'Toolbar family — addFilterRow(): a strip, not a card'),
      btn('All'), btn('Open'), btn('Mine')),
  }));
  return {
    node: section('Card system v3',
      el('p', { class: 'muted small' },
        'The reference for every page that opts in: panelPage({ v2: true }) puts ', el('code', {}, 'cards-v2 cards-v3'),
        ' on its root (a view not on panelPage puts the same classes on its own root — never on html, body or the shell). The rules are style.css\'s V2-BASE block; ',
        'the rule for every opted-in route: at most one frame above any control, no chrome node under the classes, the chrome\'s paint unchanged.'),
      page.element),
    destroy: () => { offHeaders(); page.destroy(); },
  };
}

// --- Configure kit -------------
//
// The two pieces the Configure pages share (the hub's strip and its Workspaces section), with
// sample numbers: glance() (web/ui/glance.js), then a section card (headedPanel: the bar above, the box under it)
// holding two rowGroup()s of rowCard()s (web/ui/rowCard.js). The first row is open as drawn, its card with four tabs; the other
// three open into a card with a body and no tabs. Static data, no read: the buttons only say what they would do.
// Outside the .cards-v3 root on purpose: this is the Configure pages' kit, not the card-system ladder cardsV3Depth counts.
const KIT_WS_TABS = (say) => [
  {
    key: 'sum', label: 'Summary',
    build: () => [
      el('div', { class: 'ppr-facts' }, [
        ['Repos', '16 · 1 vault'], ['Files tracked', '514'], ['Plans', '35 active · 6 draft'], ['Tasks in work', '44'],
        ['Sessions', '34 running'], ['Roles', '10 · 16 variants'],
      ].map(([k, v]) => el('div', { class: 'ppr-fact' }, el('span', { class: 'ppr-k' }, k), el('div', { class: 'ppr-v' }, v)))),
      notice('warning', '4 files of ', el('code', {}, 'kaarne/vault'), ' changed on disk since the last index.'),
    ],
  },
  {
    key: 'repos', label: 'Repos', count: 16,
    build: () => [
      dataTable({
        columns: [
          { label: 'Repo', render: (r) => el('code', {}, r[0]) },
          { label: 'Files tracked', render: (r) => r[1] },
          { label: 'Freshness', render: (r) => r[2] },
        ],
        rows: [['vault', '200', '4 changed'], ['core', '108', 'fresh'], ['tests', '50', 'fresh'], ['storage', '43', 'fresh'], ['web', '34', 'fresh'], ['mcp', '24', 'fresh']],
      }),
      el('p', { class: 'muted small' }, 'the six largest of 16 · the list, register and re-index are on the workspace page'),
    ],
  },
  {
    key: 'agents', label: 'Agents', count: 10,
    build: () => [
      el('p', { class: 'ppr-lead' }, 'Running now, by role (34 of the instance cap of 128):'),
      el('div', { class: 'chip-row' }, [['Ask AI', 10], ['Planner', 6], ['Verifier', 6], ['Senior Implementer', 3], ['Implementer', 2], ['Overseer', 2]]
        .map(([r, n]) => el('span', { class: 'ppr-chip' }, r, ' ', el('b', {}, String(n))))),
    ],
  },
  {
    key: 'people', label: 'People', count: 1,
    build: () => [
      el('p', { class: 'ppr-lead' }, el('b', {}, 'devuser'), ' (you) · instance admin'),
      el('div', {}, el('button', { class: 'btn btn-small', type: 'button', onclick: () => say('the People tab reads the members when it first opens') }, 'Members & roles')),
    ],
  },
];

const KIT_WS_HINT = 'one line each · a row opens the workspace in place · Open and Set as scope are in its card';

function configureKitSection() {
  const say = (what) => toast(`Kit: ${what}.`, { kind: 'info' });
  const stateChip = (text, tone = '') => el('span', { class: `ppr-chip${tone ? ` ${tone}` : ''}` }, el('span', { class: `ppr-dot${tone ? ` ${tone}` : ''}`, 'aria-hidden': 'true' }), text);
  const act = (text, primary = false) => el('button', { class: `btn btn-small${primary ? ' btn-primary' : ''}`, type: 'button', onclick: () => say(`${text} (the page does this)`) }, text);
  const facts = (pairs) => el('div', { class: 'ppr-facts' }, pairs.map(([k, v]) => el('div', { class: 'ppr-fact' }, el('span', { class: 'ppr-k' }, k), el('div', { class: 'ppr-v' }, v))));

  const strip = glance([
    { key: 'workspaces', label: 'Workspaces', value: '4', of: 'all of them', detail: 'game-projects · kaarne (the scope) · smoke-test · vault' },
    {
      key: 'working', label: 'Working now', value: '34', of: 'of 128', mark: marks('liveSessions'),
      detail: 'all in kaarne · 10 Ask AI · 6 Planner · 6 Verifier · 3 Senior Implementer · 2 Implementer · 2 Overseer · 1 Chief',
    },
    { key: 'repos', label: 'Repos', value: '16', of: 'in kaarne', detail: '514 files tracked, 4 changed · the other three workspaces were not read' },
    { key: 'roles', label: 'Agent roles', value: '10', detail: '16 variants · 3 gate-bearing · in kaarne' },
    { key: 'people', label: 'People', value: '1', of: 'read', detail: 'devuser, admin', full: 'the other members are not listed here', onClick: () => say('a tile with onClick is a button') },
  ], { label: 'Configure at a glance' });

  const kaarne = rowCard({
    id: 'kit-ws-kaarne', ord: 'K', title: 'kaarne', rest: 'the scope ✓', line: '16 repos · 35 active plans · 1 member read',
    chip: stateChip('34 working', 'work'), when: 'scope', state: 'live', open: true,
    card: {
      rest: 'the workspace in scope',
      chips: [stateChip('34 working', 'work')],
      actions: [act('Open workspace', true), act('Set as scope'), act('Workspace settings')],
      tabs: KIT_WS_TABS(say),
    },
  });
  const idle = ['game-projects', 'smoke-test', 'vault'].map((slug) => rowCard({
    id: `kit-ws-${slug}`, ord: slug[0].toUpperCase(), title: slug, line: 'repos and members · 0 plans', chip: stateChip('idle'),
    card: {
      chips: [stateChip('idle')],
      actions: [act('Open workspace', true), act('Set as scope')],
      body: () => facts([['Repos', '—'], ['Plans', '0'], ['Members', '—'], ['Sessions', '0 running']]),
    },
  }));

  const workspaces = headedPanel({
    title: 'Workspaces',
    summary: '1 working · 3 idle',
    className: 'kit-cfg-ws',
    body: () => [
      el('div', { class: 'ppr-bar' }, el('span', { class: 'ppr-tx ppr-hint', 'data-one': '', title: KIT_WS_HINT }, KIT_WS_HINT)),
      rowGroup({ key: 'working', title: 'Working', count: 1, why: 'agent sessions run in it', right: '34 sessions', dot: 'work', rows: [kaarne] }),
      rowGroup({ key: 'idle', title: 'Idle', count: 3, why: 'nothing runs in it', dot: '', rows: idle }),
    ],
  });

  const node = section('Configure kit — glance() and rowGroup() / rowCard()',
    el('p', { class: 'muted small' },
      'web/ui/glance.js: the one-glance strip (key, value, "of N", one detail line, a mark). web/ui/rowCard.js: a group of one-line rows; a row opens in place (click, Enter or Space) into a child card whose first row is its band (chevron, title, chips, actions), then tabs, each pane built when it first shows.'),
    strip,
    workspaces.element);
  node.classList.add('kit-configure');
  return { node, destroy: () => workspaces.destroy() };
}

// --- Two stacks ---------------
//
// The stack ratio of the Configure pages (style.css block CONFIGURE-STACKS): a panelPage that passes `columns` with `from` and `minWidth`
// and puts .ui-stacks-main-side on its root is ONE column under a 1900 px window (or while the page itself is under 1200 px) and two
// stacks, main : side = 1.35 : 1, from there on. Hide both side sections (their ×) and the main stack takes the whole width back.
// Layout key kaarne.page.kit-stacks.layout.v1.
function stacksSection() {
  const lines = (n, what) => (body) => {
    for (let i = 1; i <= n; i += 1) body.append(el('p', { class: 'small' }, `${what} line ${i}`));
    return {};
  };
  const page = panelPage({
    key: 'kit-stacks',
    panels: [
      { id: 'main', title: 'Main', icon: 'dashboard', mount: lines(6, 'main') },
      { id: 'side', title: 'Side', icon: 'terminal', mount: lines(3, 'side') },
      { id: 'more', title: 'More', icon: 'settings', mount: lines(2, 'more') },
    ],
    columns: { detail: ['side', 'more'], from: PAGE_WIDE_FROM_PX, minWidth: PAGE_STACKS_MIN_PX },
  });
  page.element.classList.add('ui-stacks-main-side', 'kit-stacks');
  return {
    node: section('Two stacks',
      el('p', { class: 'muted small' }, 'panelPage({ columns: { detail, from: 1900, minWidth: 1200 } }) + .ui-stacks-main-side: one column under a 1900 px window or a page under 1200 px; from there a main and a side stack, 1.35 : 1. A stack whose sections are all hidden gives its width back.'),
      el('div', { class: 'kit-page-demo' }, page.element)),
    destroy: () => page.destroy(),
  };
}

export async function render(container, ctx) {
  const header = pageHeader(ctx, {
    crumbs: [{ label: 'Kit' }],
    title: 'Component kit',
    sub: 'Every web/ui/ component, every state, both themes — the review surface.',
    actions: [
      el('button', { class: 'btn btn-small', type: 'button', onclick: () => toast('Action clicked — this button lives in ctx.actionsSlot.', { kind: 'info' }) }, 'Sample action'),
      el('button', { class: 'btn btn-primary btn-small', type: 'button', onclick: () => toast('Primary action clicked.', { kind: 'good' }) }, '+ New'),
    ],
  });

  const pageDemo = pageTemplateSection();
  const cardSystem = cardSystemSection();
  const configureKit = configureKitSection();
  const stacks = stacksSection();
  replace(container,
    header,
    toolbar(
      el('span', { class: 'muted small' }, icon('code'), ' Toggle theme with the "Theme" button in the content bar — every section below reads the same CSS custom properties.'),
    ),
    cardSystem.node,
    configureKit.node,
    stacks.node,
    statesSection(),
    cardsSection(),
    cardFamiliesSection(),
    stateCardsSection(),
    chartsSection(),
    graphSection(),
    staleCardSection(),
    listSection(),
    formSection(),
    dialogSection(),
    chipsSection(),
    prefsSection(),
    panelsSection(),
    pageDemo.node);
  return () => { cardSystem.destroy(); configureKit.destroy(); stacks.destroy(); pageDemo.destroy(); };
}
