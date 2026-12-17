// SPDX-License-Identifier: AGPL-3.0-or-later
// Semantic atlas view — the WebGL graph explorer's home in the SPA
// (WebGL-first, available in the plain browser — not desktop-gated).
// All rendering happens in
// web/atlas/renderer.js; this file is the screen chrome, the repo picker,
// and the /api/graph fetch + a synchronous v1 layout pass.
//
// symbol drill-in: a file's symbol graph
// (/api/graph?level=symbol) loads into the SAME canvas — the renderer is
// data-agnostic (positions + edge index pairs only, see layoutGraph
// below), so drilling in is just a second fetch + a second setGraph()
// call, no renderer changes.
//
// A node click does not navigate by itself. It
// selects the node (persistent highlight, not just hover) and opens an
// inline card below the canvas with that node's immediate links
// (selectNode/renderCard below); "view this file's symbols" and "open
// this symbol's file in Explorer" are now explicit actions inside that
// card, and clicking a link row inside the card drills further by
// re-selecting — same card slot, no re-centering (no renderer.centerOn
// API exists to do that with).
//
// v1 scope, stated plainly: symbol nodes render in the renderer's one
// uniform color (no per-kind coloring — that needs a renderer.js API
// this pass didn't add), and there is no keyboard-driven WAY TO SELECT a
// node in the first place (the canvas hit-test is pointer-only) — once
// selected, though, the card's own buttons/links are ordinary focusable
// DOM. Both are honest limitations, not silent gaps.
//
// The .atlas-node-card below
// (renderCard()) is a DELIBERATE exception, left off the kit's card():
// its head/body layout is driven by the renderer's own selection state
// (outgoing/incoming link rows keyed to canvas node indices, a drill-down
// action that changes shape between file/symbol level) in a way the kit's
// fixed title/chips/actions/body slots don't fit cleanly — the audit
// flagged it WebGL-adjacent up front for exactly this reason. Documented
// here and in the #/kit gallery (kit.js's cardsSection) rather than left
// silently unconverted.

import { el, replace, notice, breadcrumb, fmtCount } from '../dom.js';
import { api, friendlyMessage, listAllRepos } from '../api.js';
import { AtlasRenderer } from '../atlas/renderer.js';
import { pageHeader, headedPanel, CARDS_V2_CLASSES } from '../ui/page.js';
import { pageScope, pickWorkspace, reposInScope, repoInScope } from './codeScope.js';

// A real force-directed layout belongs in a Worker streaming positions in
// (renderer.js's own TODO list — not solved here). This is the simplest
// thing that produces a readable spread for what /api/graph returns
// today: deterministic ring placement first (always correct, O(n)), then
// an O(n^2) repulsion + spring-attraction pass ONLY below a node count
// where that's cheap enough to run synchronously without freezing the
// tab — past that threshold the ring placement is left as the honest,
// if less pretty, answer rather than pretending to lay out 2,000 nodes
// on the main thread.
function layoutGraph(nodes, edges) {
  const n = nodes.length;
  const positions = nodes.map((_, i) => {
    const angle = (i / Math.max(1, n)) * Math.PI * 2;
    const r = 220 + (i % 7) * 45;
    return { x: Math.cos(angle) * r, y: Math.sin(angle) * r };
  });
  const indexById = new Map(nodes.map((node, i) => [node.id, i]));

  if (n > 1 && n <= 500) {
    const iterations = Math.max(20, Math.min(150, Math.round(6000 / n)));
    for (let iter = 0; iter < iterations; iter++) {
      for (let i = 0; i < n; i++) {
        for (let j = i + 1; j < n; j++) {
          let dx = positions[i].x - positions[j].x;
          let dy = positions[i].y - positions[j].y;
          const distSq = dx * dx + dy * dy || 0.01;
          const dist = Math.sqrt(distSq);
          const force = 4000 / distSq;
          dx /= dist; dy /= dist;
          positions[i].x += dx * force; positions[i].y += dy * force;
          positions[j].x -= dx * force; positions[j].y -= dy * force;
        }
      }
      for (const edge of edges) {
        const a = indexById.get(edge.src);
        const b = indexById.get(edge.dst);
        if (a == null || b == null || a === b) continue;
        const dx = positions[b].x - positions[a].x;
        const dy = positions[b].y - positions[a].y;
        const dist = Math.sqrt(dx * dx + dy * dy) || 0.01;
        const pull = (dist - 140) * 0.02;
        const ux = dx / dist, uy = dy / dist;
        positions[a].x += ux * pull; positions[a].y += uy * pull;
        positions[b].x -= ux * pull; positions[b].y -= uy * pull;
      }
    }
  }

  // weight rides along so the renderer's base edge pass
  // can scale alpha by it instead of drawing every relationship at one
  // flat opacity regardless of how many calls/includes it represents.
  const layoutEdges = [];
  for (const edge of edges) {
    const a = indexById.get(edge.src);
    const b = indexById.get(edge.dst);
    if (a == null || b == null || a === b) continue;
    layoutEdges.push([a, b, edge.weight]);
  }
  return { positions, layoutEdges };
}

// A click does not navigate away immediately. It selects the node (a persistent highlight,
// not just hover — see renderer.js's setSelected) and opens an inline card
// below the canvas showing its immediate links; the old instant-navigate
// behaviors (drill into a file's symbols / open a symbol's file in
// Explorer) become explicit actions INSIDE that card instead, so a
// keyboard/non-mouse user gets a real focusable button rather than a bare
// canvas click as the only way in.
// The Atlas is not on panelPage, so the page's own root carries the card-system classes
// (style.css V2-BASE). The canvas is the page (L0, no frame — V2-BASE's graph rule), the
// overlay is one leaf card on it, the project picker a strip, and a graph that fails to load is an inset in the overlay
// (its notice a glyph line) instead of a framed notice on a framed overlay on a framed canvas.
const pageRoot = (...children) => el('div', { class: `${CARDS_V2_CLASSES} atlas-page` }, ...children);
const loadFailed = (e) => el('div', { class: 'inset atlas-overlay-error' }, notice('critical', friendlyMessage(e)));

const FILE_HOVER_HINT = 'hover a file for details · click to select it and see its links';
const SYMBOL_HOVER_HINT = 'hover a symbol for details · click to select it and see its links';

export async function render(container, ctx) {
  const canvas = el('canvas', { class: 'atlas-canvas' });
  const hoverLine = el('span', { class: 'muted' }, FILE_HOVER_HINT);
  const countLine = el('div', {}, el('span', { class: 'muted' }, 'loading graph…'));
  const overlay = el('div', { class: 'atlas-overlay' }, countLine, hoverLine);
  // Drill-in state: 'file' (the repo-wide graph) or 'symbol' (one file's
  // call/inherits graph). `drilled` carries the file we're inside, so
  // "Open in Explorer" and the breadcrumb both know where to point.
  let level = 'file';
  let drilled = null; // { id, path } while level === 'symbol'
  const headerActions = el('div', { class: 'atlas-header-actions' });

  // The project picker lists the scope's workspace (a repo scope also selects its repo).
  // Under All there is no workspace to draw: the page offers one button per workspace.
  const sc = pageScope(ctx);
  if (sc.shape === 'all') {
    replace(container, pageRoot(
      pageHeader(ctx, { title: 'Atlas' }),
      await pickWorkspace(ctx, { text: 'Pick a workspace — the atlas draws the repos of one workspace.' })));
    return;
  }
  let repos;
  try {
    repos = await listAllRepos();
  } catch (e) {
    replace(container, pageRoot(notice('critical', friendlyMessage(e))));
    return;
  }
  repos = reposInScope(repos, sc);
  if (!repos.length) {
    replace(container, pageRoot(
      pageHeader(ctx, { title: 'Atlas' }),
      notice('info', 'No projects registered yet — the atlas has nothing to draw until a repo is indexed.')));
    return;
  }

  const select = el('select', {}, repos.map((r) => el('option', { value: String(r.id) }, r.label)));
  const scoped = repoInScope(repos, sc);
  if (scoped) select.value = String(scoped.id);

  function updateCrumb() {
    const crumbs = [{ label: 'Code', onClick: () => ctx.navigate('#/code') }, { label: 'Atlas', onClick: level === 'symbol' ? () => loadRepo(select.value) : null }];
    if (level === 'symbol' && drilled) {
      crumbs.push({ label: drilled.path });
    }
    replace(ctx.crumbSlot, breadcrumb(crumbs));
  }

  // The inline "immediate links" card. Lives in the
  // screen-chrome half of this file (see the file comment at the top),
  // never inside the WebGL canvas — renderer.js stays a pure {nodes,
  // edges} consumer, so the card is ordinary DOM below atlas-wrap, not an
  // overlay positioned at the node's screen coordinates. Bounded height
  // (.atlas-node-card in style.css) keeps it "tallish, not full space".
  const cardSlot = el('div', { class: 'atlas-card-slot' });

  replace(container, pageRoot(
    pageHeader(ctx, { title: 'Atlas' }),
    el('div', { class: 'atlas-header-row' },
      el('p', { class: 'muted' }, 'Drag to pan, scroll to zoom.'),
      headerActions),
    el('div', { class: 'form-row atlas-picker' }, el('label', { class: 'field' }, el('span', {}, 'Project'), select)),
    el('div', { class: 'atlas-wrap' }, canvas, overlay),
    cardSlot));
  updateCrumb();

  let renderer;
  try {
    renderer = new AtlasRenderer(canvas);
  } catch (e) {
    // No canvas-2d/DOM fallback on purpose (see renderer.js's file
    // comment) — an honest message beats a slow lookalike.
    replace(container, pageRoot(notice('warning', 'The atlas needs WebGL2, which this browser/webview did not provide. ' + String(e.message ?? e))));
    return;
  }

  let nodesById = [];
  // The raw {src,dst,kind,weight} edges from whichever
  // /api/graph fetch is currently loaded (file-level: calls/includes;
  // symbol-level: calls/inherits) and an id->array-index map
  // (array index doubles as the renderer's own node index, since
  // layoutGraph/setGraph both preserve nodes[] order). Both are the
  // source the card reads to answer "what links to/from this node" —
  // no separate fetch, the graph already carries it.
  let currentEdges = [];
  let idToIndex = new Map();

  function closeCard() {
    renderer.setSelected(null);
    replace(cardSlot);
  }

  function nodeLabel(node) {
    return level === 'symbol' ? (node.qualifiedName || node.name) : node.path;
  }

  // Edge kinds today: calls + includes at file level,
  // calls + inherits at symbol level. Anything else still renders under
  // its own literal kind rather than silently dropping — honest over
  // clever if the graph ever grows a kind this list doesn't know yet.
  function edgeKindLabel(kind) {
    return kind;
  }

  function linksForNode(node) {
    return currentEdges
      .filter((e) => e.src === node.id || e.dst === node.id)
      .map((e) => {
        const outgoing = e.src === node.id;
        const otherIndex = idToIndex.get(outgoing ? e.dst : e.src);
        return { edge: e, outgoing, otherIndex, other: nodesById[otherIndex] };
      })
      .filter((row) => row.other);
  }

  // Selects node `index`: persistent highlight on the
  // canvas (renderer.setSelected, not tied to hover) plus the inline card.
  // Also the drill-down entry point: a link row inside the card calls this
  // again with the OTHER node's index, so following a link just re-renders
  // the card in place rather than re-centering the camera or leaving the
  // page — no renderer.centerOn API exists yet, and this keeps whatever
  // pan/zoom the user set up untouched.
  function selectNode(index) {
    const node = nodesById[index];
    if (!node) return;
    renderer.setSelected(index);
    renderCard(node);
  }

  function renderCard(node) {
    const links = linksForNode(node);
    const outgoing = links.filter((l) => l.outgoing);
    const incoming = links.filter((l) => !l.outgoing);

    function linkRow(row) {
      return el('button', {
        class: 'chip', type: 'button',
        title: `${row.outgoing ? 'follows' : 'followed from'} ${edgeKindLabel(row.edge.kind)} — drill into this node`,
        onclick: () => selectNode(row.otherIndex),
      }, el('span', { class: 'chip-rel' }, edgeKindLabel(row.edge.kind)), el('span', { class: 'mono' }, nodeLabel(row.other)));
    }

    // The old click-to-navigate behaviors
    // become explicit actions here instead of firing on the bare
    // canvas click — a real focusable button/link either way.
    const drillAction = level === 'file'
      ? el('button', { class: 'btn btn-small', type: 'button', onclick: () => loadSymbols(node.id, node.path) }, 'View symbols →')
      : el('a', {
          class: 'btn btn-small',
          href: `#/repos/${select.value}/browse?path=${encodeURIComponent(drilled.path)}`,
        }, 'Open file in Explorer →');

    // The node's name, its degree line and the two buttons are the header above the card; the links are the box.
    replace(cardSlot,
      headedPanel({
        title: el('span', { class: 'atlas-node-card-title mono' }, nodeLabel(node)),
        summary: level === 'symbol'
          ? `${node.kind} — in ${node.inDegree} / out ${node.outDegree}`
          : `${node.symbolCount} symbol(s) — in ${node.inDegree} / out ${node.outDegree}`,
        actions: [drillAction, el('button', { class: 'btn btn-small', type: 'button', 'aria-label': 'Close', onclick: closeCard }, 'Close')],
        className: 'atlas-node-card',
        body: el('div', { class: 'atlas-node-card-body' },
          links.length === 0
            ? el('div', { class: 'muted' }, 'No immediate links recorded for this node.')
            : [
                outgoing.length ? el('div', {},
                  el('div', { class: 'muted small' }, `Outgoing (${outgoing.length})`),
                  el('div', { class: 'chip-row' }, outgoing.map(linkRow))) : null,
                incoming.length ? el('div', {},
                  el('div', { class: 'muted small' }, `Incoming (${incoming.length})`),
                  el('div', { class: 'chip-row' }, incoming.map(linkRow))) : null,
              ]),
      }).element);
  }

  function drawHeaderActions() {
    replace(headerActions, level === 'symbol'
      ? [
          el('button', { class: 'btn btn-small', type: 'button', onclick: () => loadRepo(select.value) }, '← All files'),
          el('a', {
            class: 'btn btn-small', href: `#/repos/${select.value}/browse?path=${encodeURIComponent(drilled.path)}`,
          }, 'Open in Explorer →'),
        ]
      : null);
  }

  async function loadRepo(repoId) {
    level = 'file';
    drilled = null;
    closeCard();
    replace(hoverLine, FILE_HOVER_HINT);
    drawHeaderActions();
    updateCrumb();
    replace(countLine, el('span', { class: 'muted' }, 'loading graph…'));
    let graph;
    try {
      graph = await api.get(`/api/graph?repo=${repoId}&level=file`);
    } catch (e) {
      replace(countLine, loadFailed(e));
      return;
    }
    const { positions, layoutEdges } = layoutGraph(graph.nodes, graph.edges);
    nodesById = graph.nodes;
    currentEdges = graph.edges;
    idToIndex = new Map(graph.nodes.map((n, i) => [n.id, i]));
    renderer.setGraph({ nodes: positions, edges: layoutEdges });
    replace(countLine,
      el('div', {},
        el('span', { class: 'mono' }, fmtCount(graph.nodes.length)), ' files · ',
        el('span', { class: 'mono' }, fmtCount(graph.edges.length)), ' relationships'),
      graph.truncated
        ? el('div', { class: 'atlas-overlay-note' }, 'truncated — this project has more files than the atlas draws at once')
        : null);
  }

  // The drill-in itself: same canvas, same renderer,
  // just a second /api/graph fetch scoped to one file's symbols.
  async function loadSymbols(fileId, filePath) {
    level = 'symbol';
    drilled = { id: fileId, path: filePath };
    closeCard();
    replace(hoverLine, SYMBOL_HOVER_HINT);
    drawHeaderActions();
    updateCrumb();
    replace(countLine, el('span', { class: 'muted' }, 'loading symbols…'));
    let graph;
    try {
      graph = await api.get(`/api/graph?level=symbol&file=${fileId}`);
    } catch (e) {
      replace(countLine, loadFailed(e));
      return;
    }
    const { positions, layoutEdges } = layoutGraph(graph.nodes, graph.edges);
    nodesById = graph.nodes;
    currentEdges = graph.edges;
    idToIndex = new Map(graph.nodes.map((n, i) => [n.id, i]));
    renderer.setGraph({ nodes: positions, edges: layoutEdges });
    replace(countLine,
      graph.nodes.length
        ? el('div', {},
            el('span', { class: 'mono' }, fmtCount(graph.nodes.length)), ' symbol(s) · ',
            el('span', { class: 'mono' }, fmtCount(graph.edges.length)), ' edge(s)')
        : el('div', { class: 'muted' }, 'No symbols recorded for this file.'));
  }

  renderer.onHover = (index) => {
    const node = index == null ? null : nodesById[index];
    if (!node) {
      replace(hoverLine, level === 'symbol' ? SYMBOL_HOVER_HINT : FILE_HOVER_HINT);
      return;
    }
    replace(hoverLine, level === 'symbol'
      ? el('span', {},
          el('span', { class: 'mono' }, node.qualifiedName || node.name), ` — ${node.kind}`,
          ` (in ${node.inDegree} / out ${node.outDegree})`)
      : el('span', {}, el('span', { class: 'mono' }, node.path), ` — ${node.symbolCount} symbol(s)`));
  };
  // A click selects + opens the card (see selectNode's own
  // comment); a click that hits empty canvas closes it, the conventional
  // deselect gesture.
  renderer.onNodeClick = (index) => selectNode(index);
  renderer.onBackgroundClick = () => closeCard();

  select.addEventListener('change', () => loadRepo(select.value));
  renderer.start(); // also self-detects a detached canvas (see renderer.js), belt-and-suspenders
  await loadRepo(select.value);

  // The router-contract teardown: destroy() is idempotent (see
  // renderer.js), so calling it here just stops the WebGL rAF loop and
  // frees the context immediately on navigation, instead of waiting for
  // start()'s own next-frame isConnected check to notice the canvas is gone.
  return () => renderer.destroy();
}
