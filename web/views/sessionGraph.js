// SPDX-License-Identifier: AGPL-3.0-or-later
// web/views/sessionGraph.js — the session board: DOM
// node cards over an SVG edge layer (this file's whole shape), with
// incremental turn/tool/file counters straight off the list row (the
// outline route + AgentSessionJson.cpp's turnCount/
// toolCallCount/filesTouched), fed by the shared sessionStore.js poll (this
// component is a pure render layer over whatever rows its caller hands
// it, no fetch/poll of its own except the on-demand outline/question
// reads below), and per-theme glow (every color reference here is a
// --state-*/--glow-*/--tool-* CSS custom property from style.css's
// Layer 1 tokens, never a hardcoded hex, so light/dark both "just work").
//
// Replaces the old delegationGraph/graphNode pair in orchestratorBoard.js
// (unstyled L/W SVG circles at fixed pixel constants) with a layered
// left-to-right graph: session nodes sit in a depth-indexed lane (a
// top-level lead/standalone at column 0, its own workers at column 1, THEIR
// workers at column 2, and so on to whatever depth the data has —
// there is no depth cap), then
// ALL turns share one lane one column past the deepest session column
// anywhere in this render, and all tool-call groups/files/single-call
// previews/questions share the lane one past that. Turns/leaves getting
// their own shared lane (rather than being depth-indexed per session too)
// is what keeps the depth<=1 case — a lead plus its direct workers, no
// deeper nesting, the common case today — pixel-identical to the old fixed
// columns 0/1/2/3: with no session anywhere deeper than 1, the turn lane
// still lands on column 2 and the leaf lane on column 3, exactly as
// before (see buildTree's own TURN_COLUMN/LEAF_COLUMN comment below for the
// exact math). Once a real 3rd+ generation exists in the same render, its
// deeper session columns push the shared turn/leaf lanes further right for
// EVERYONE in that render, including a shallow sibling tree — a visible
// tradeoff (a shallow tree's turns end up with a wide gap before them) of
// "one shared lane" over "depth-indexed turns too," accepted here because
// it's what keeps today's common case exactly unchanged.
//
// DOM cards, not SVG nodes: every card is built through the
// component kit's card() (web/ui/card.js), so a graph node reads as real
// selectable/keyboard-focusable text with real chips, not a shape with a
// label glued on. The edges connecting them are a separate SVG layer
// UNDERNEATH the card layer (painted first, same z-order trick atlas.js's
// own node/edge split uses) — cubic beziers, vector-effect:
// non-scaling-stroke so pinch/wheel zoom (a CSS transform on the shared
// .sg-world layer both this SVG and the card layer live in) never turns a
// thin edge into a thick one or a hairline. Edge colour + dash are read
// off the TARGET (child) node's own state, not the source's — see
// edgeStyleFor below — so a needs-you question at the far right visibly
// tints the edge feeding it, and a needs-you WORKER session (sessionNeedsYou: idle AND
// it waits for the user, the same rule the collapsed card's own glow reads)
// tints the edge feeding IT from the lead. That's the "a needs-you leaf
// lights the path back to the lead" reading of the plan's own wording,
// without trying to bubble a synthetic "does any descendant need you"
// flag through columns that don't otherwise carry session state at all
// (groups/files/calls carry a tool colour, not a
// session-state colour).
//
// Positions are never fixed pixel constants (the old file's own
// GRAPH_NODE_R/GRAPH_CHILD_GAP/etc): layoutLayers() below measures every card's
// real offsetWidth/offsetHeight (synchronously right after it's built —
// cheap at this node count) and a shared ResizeObserver re-measures and
// re-lays-out on any LATER size change (a theme swap changing padding, a
// window resize changing wrap, a long title's line count) — literally
// "positions from measured card sizes via ResizeObserver," not just on
// first paint.
//
// Expansion state (which sessions/turns are opened) lives in this
// component's OWN closure (expandedSessions/expandedTurns Sets), not in
// anything sessionStore.js patches — createSessionGraph() is built ONCE
// per section and its `update(rows)` is called again on every later poll
// tick (orchestratorBoard.js keeps the same instance across
// reconcileChildren patches, see that file's own comment on
// `.__sessionGraph`), so a session left open through three store patches
// stays open through three store patches, exactly the survives-patches
// requirement.

import { el, replace, badge, fmtAgo, openModal, notice, reconcileChildren } from '../dom.js';
import { api, friendlyMessage } from '../api.js';
import { sleepSummary, wakeButton } from './wakeLog.js';
import { card } from '../ui/card.js';
import { navigateHash } from '../ui/tabRoute.js'; // A pinned tab's own route
import { bezierPath, layoutLayers, bindPanZoom, graphCanvas, regionLayer } from '../ui/graph.js';
import { chip, questionChip } from '../ui/chips.js';
import { loading, errorNotice } from '../ui/states.js';
import { AGENT_TOOL_NAMES } from './toolCallBlock.js';
import { openQuestionNode, answeredQuestionNode, withdrawnQuestionNode } from './workQuestionCard.js';
import { buildSessionTree, sessionState } from './sessionTree.js';
import { stateWord, stateTone } from '../ui/sessionStateWords.js'; // The one state -> word table
import { sessionWord } from './boardGroups.js';
import { sessionNeedsYou } from '../attentionKinds.js'; // The one "needs you" rule for a session (the tree and the board count by it)
import { orgGroupHead, orgChartLine, orgUserBand } from './orgGroupHead.js'; // The one chart-node header
import { chip as orgChip, fmtTokens } from './orgChart.js';
import { roleWord, shortItem, bindingParts } from './sessionGraphTitles.js';
import { CARDS_V2_CLASSES } from '../ui/page.js';
import { assignControl, boundChipText } from './orgAssign.js'; // The Assign control on an unbound card
import { readKey, writeKey } from '../ui/prefs.js';

const SVG_NS = 'http://www.w3.org/2000/svg';

// Gaps between columns / sibling subtrees / separate root bands — the
// ONLY layout numbers in this file that are constants, and even these
// never position a card directly; they're spacing inputs to layoutLayers()
// below, which does all real positioning from measured sizes.
const COLUMN_GAP = 56;
const ROW_GAP = 14;
const ROOT_GAP = 30;

// Graph x releases (regions) - the band layout's spacing inputs,
// the mock-up's numbers. Like the three above they never place a card
// directly: the bands are stacked from MEASURED header/notice sizes.
const REGION_PAD = 10;
const REGION_HDR_GAP = 8;
const REGION_INDENT = 14;
const REGION_STAGE_GAP = 12;
const REGION_RELEASE_GAP = 22;
const REGION_MIN_WIDTH = 960;

// The org layout's spacing inputs. A chart node is a REGION,
// the regions of one chart level are a COLUMN. Like the numbers above they never place a card directly: every region
// is sized from its MEASURED header block and from layoutLayers over its own cards.
const ORG_PAD = 12;          // a region's inner margin around its cards: left = right = bottom
const ORG_HDR_GAP = 8;       // the header block -> the first card
const ORG_CARD_GAP = ROW_GAP; // two cards of one node
const ORG_SUBCOL_GAP = 16;   // two sub-columns of one node (a node with more than ORG_WRAP_AT cards)
const ORG_COL_GAP = 44;      // two chart levels
const ORG_NODE_GAP = 14;     // two nodes of one level
const ORG_BAND_GAP = 14;     // user band -> columns -> Unassigned
const ORG_LINE_GAP = 6;      // the chart line -> the user band
const ORG_CHART_GAP = 30;    // two charts' blocks
const ORG_MIN_INNER = 268;   // a region with no card drawn (empty, folded) is still one card wide
const ORG_MIN_WIDTH = 620;   // a chart of one narrow column still gets a band this wide
const ORG_WRAP_AT = 8;       // cards per sub-column
const ORG_FIT_MIN = 0.01;    // Fit in the org layout shows the whole chart: this is only a guard, far below any real canvas
const ORG_FIT_FLOOR = 0.55;  // the opening zoom never goes below this (0.6 left a 20-session chart past a 2K-portrait canvas)
const ORG_EDGE_REACH = 14;   // How far left a same-column spawn edge's control points sit (the curve bulges 3/4 of it: inside ORG_PAD)
// Which chart nodes are folded, per browser: a JSON array of NodeGroup keys (`<workspace>|<chartId>|<node>`).
const ORG_FOLD_KEY = 'kaarne.orchestratorBoard.orgFold.v1';

function loadOrgFolds() {
  try {
    const v = JSON.parse(readKey(ORG_FOLD_KEY) ?? '[]');
    return new Set(Array.isArray(v) ? v.filter((k) => typeof k === 'string') : []);
  } catch { return new Set(); }
}
function saveOrgFolds(set) {
  try { writeKey(ORG_FOLD_KEY, JSON.stringify([...set])); } catch { /* storage full/disabled: the fold lasts for this page view */ }
}

// --- tool-family classification (group/files/call chip colour) -------------
// No existing classifier maps a tool_use name to Read/Edit/Bash/Agent/
// other anywhere in web/ (toolCallBlock.js only distinguishes "is this an
// agent spawn" via its own exported AGENT_TOOL_NAMES, reused here rather
// than duplicated) — style.css's --tool-* tokens were
// added FOR this graph's group chips and had no consumer before this file.
const READ_TOOLS = new Set(['Read', 'Grep', 'Glob', 'NotebookRead', 'WebFetch', 'WebSearch']);
const EDIT_TOOLS = new Set(['Edit', 'Write', 'MultiEdit', 'NotebookEdit']);
const BASH_TOOLS = new Set(['Bash', 'BashOutput', 'KillShell']);

function toolFamily(name) {
  if (AGENT_TOOL_NAMES.has(name)) return 'agent';
  if (READ_TOOLS.has(name)) return 'read';
  if (EDIT_TOOLS.has(name)) return 'edit';
  if (BASH_TOOLS.has(name)) return 'bash';
  return 'other';
}

function truncateTail(text, max = 44) {
  if (typeof text !== 'string') return String(text ?? '');
  return text.length > max ? `…${text.slice(-(max - 1))}` : text;
}

// --- edges (pure — no closures needed, operate on node geometry only) ------
// bezierPath/layoutLayers/bindPanZoom/graphCanvas are the generic primitives
// in web/ui/graph.js; only the session-specific styling is here.

// Colour + dash read off the TARGET (child) node's own state — see this
// file's header comment for why that's the rule rather than the source's.
function edgeStyleFor(child) {
  if (child.kind === 'session') {
    const s = sessionState(child.row);
    return { stroke: `var(--state-${s})`, dash: s === 'needs-you' ? '6 4' : null, needsYou: s === 'needs-you' };
  }
  if (child.kind === 'change') {
    // Honest states only: landed reads as done, gated (attested, waits to land) as working.
    return { stroke: child.change.status === 'landed' ? 'var(--state-done)' : 'var(--state-working)', dash: null, needsYou: false };
  }
  if (child.kind === 'turn') {
    const openQ = (child.turn.questions ?? []).some((q) => q.status === 'open');
    if (openQ) return { stroke: 'var(--state-needs-you)', dash: '6 4', needsYou: true };
    const s = sessionState(child.ownerRow);
    return { stroke: `var(--state-${s})`, dash: null, needsYou: false };
  }
  if (child.kind === 'group' || child.kind === 'files' || child.kind === 'call') {
    return { stroke: `var(--tool-${toolFamily(child.group?.tool)})`, dash: null, needsYou: false };
  }
  if (child.kind === 'question') {
    const open = child.question.status === 'open';
    return { stroke: open ? 'var(--state-needs-you)' : 'var(--text-muted)', dash: open ? '6 4' : null, needsYou: open };
  }
  return { stroke: 'var(--hairline)', dash: null, needsYou: false };
}

function edgeGeometry(parent, child) {
  const x1 = parent.x + (parent.el?.offsetWidth || 0);
  const y1 = parent.y + (parent.el?.offsetHeight || 0) / 2;
  const x2 = child.x;
  const y2 = child.y + (child.el?.offsetHeight || 0) / 2;
  return { x1, y1, x2, y2 };
}

function buildEdgePath(edge) {
  const path = document.createElementNS(SVG_NS, 'path');
  path.setAttribute('class', 'sg-edge');
  updateEdgePath(path, edge);
  return path;
}

function updateEdgePath(path, edge) {
  const { x1, y1, x2, y2 } = edgeGeometry(edge.parent, edge.child);
  path.setAttribute('d', bezierPath(x1, y1, x2, y2));
  const style = edgeStyleFor(edge.child);
  path.setAttribute('stroke', style.stroke);
  if (style.dash) path.setAttribute('stroke-dasharray', style.dash);
  else path.removeAttribute('stroke-dasharray');
  path.setAttribute('class', `sg-edge${style.needsYou ? ' sg-edge-needs-you' : ''}`);
}

// A spawn edge of the org layout: from the lead's box `a` to the worker's box `b`, each { x, y, w, h }
// (a card, or the header block of a folded region). The lead's column decides the side it leaves from:
//   the worker sits right of it  -> right-middle to left-middle, the bezier of every other edge;
//   the worker sits left of it   -> left-middle to right-middle, the same curve mirrored;
//   the two share a column       -> a bracket in the margin LEFT of both, left-middle to left-middle. (Top to bottom would run
//                                   behind every card stacked between the two.)
function orgEdgePath(a, b) {
  const ay = a.y + a.h / 2;
  const by = b.y + b.h / 2;
  if (b.x >= a.x + a.w) return bezierPath(a.x + a.w, ay, b.x, by);
  if (b.x + b.w <= a.x) return bezierPath(a.x, ay, b.x + b.w, by);
  const cx = Math.min(a.x, b.x) - ORG_EDGE_REACH;
  return `M ${a.x} ${ay} C ${cx} ${ay}, ${cx} ${by}, ${b.x} ${by}`;
}


// --- release -> stage headers (pure DOM builders) -----------------------
// The same vocabulary the Cockpit's grouped tree draws (boardTree.js): version
// chip, lifecycle badge, plans x/y, gate strip (the board-gate-* classes, so the
// squares are the cockpit's), fold line, train line, idle notice. boardTree
// keeps its builders private and is not this task's to edit, so the few lines
// of markup are repeated here against the same classes. Hrefs: the release
// title -> #/work/goals/:id, a stage title -> #/work/goals/:id/stages.

const lifecycleWord = (g) => g.goal?.lifecycle ?? (g.release?.status === 'current' ? 'open' : g.release?.status ?? '');
const lifecycleTone = (word) => (word === 'open' ? 'info' : word === 'released' || word === 'reached' ? 'good' : 'neutral');
const goalHref = (g) => `#/work/goals/${encodeURIComponent(g.release.goalId)}`;

function gateStripNode(strip, label) {
  if (!strip?.total) return null;
  return el('span', { class: 'board-gate-strip', role: 'img', 'aria-label': `${label ?? 'gate'} ${strip.done} of ${strip.total}` },
    label ? el('span', { class: 'board-gate-strip-label' }, label) : null,
    el('span', { class: 'board-gate-squares' },
      ...strip.squares.map((q) => el('span', { class: `board-gate-sq board-gate-sq-${q.tone}`, title: q.title }))),
    el('span', { class: 'board-gate-strip-count muted' }, `${strip.done}/${strip.total}`));
}

// The text under a stage header (boardTree's group notice, word for word).
function stageNoticeText(sg) {
  const n = sg.entries.length;
  if (sg.idle) {
    return `Nothing in flight here. ${sg.activePlans} active plan${sg.activePlans === 1 ? ' has' : 's have'} no session on ${sg.activePlans === 1 ? 'it' : 'them'} — the gate stays open until a lane picks them up or the owner closes them.`;
  }
  if (sg.stage?.status === 'planned' && n) return 'A lane in a locked stage may implement, but its change cannot land until the stage opens.';
  return '';
}

function releaseHeaderContent(item, train) {
  const g = item.g;
  const rel = g.release;
  const chev = el('span', { class: 'sg-region-chev', 'aria-hidden': 'true' }, item.collapsed ? '▸' : '▾');
  if (!rel) {
    return [chev, el('span', { class: 'sg-region-ttl muted' }, 'No release'),
      el('span', { class: 'sg-region-fold muted' }, `${sessionWord(g.count)} — their plan is bound to no goal`)];
  }
  const word = lifecycleWord(g);
  return [chev,
    rel.tag ? el('span', { class: 'sg-region-ver board-version-chip mono', title: 'the release tag' }, rel.tag) : null,
    el('a', { class: 'sg-region-ttl', href: goalHref(g) }, rel.title),
    badge(lifecycleTone(word), word),
    g.plans ? el('span', { class: 'sg-region-fold muted' }, `${g.plans.done}/${g.plans.total} plans`) : null,
    gateStripNode(g.strip, 'release gate'),
    g.foldedText ? el('span', { class: 'sg-region-fold muted sg-region-foldline' }, g.foldedText, ` · ${g.foldedChanges} changes`) : null,
    el('span', { class: 'sg-region-sp' }),
    word === 'open' && train ? el('span', { class: 'sg-region-train' }, el('b', {}, 'Train'), el('span', {}, train)) : null,
    el('span', { class: 'sg-region-fold muted' }, sessionWord(g.count))];
}

function stageHeaderContent(item) {
  const { sg, g } = item;
  const st = sg.stage;
  const chev = el('span', { class: 'sg-region-chev', 'aria-hidden': 'true' }, item.collapsed ? '▸' : '▾');
  const count = el('span', { class: 'sg-region-fold muted' }, sessionWord(sg.entries.length));
  if (sg.kind === 'level') {
    return [chev, el('span', { class: 'sg-region-num muted' }, '—'), el('span', { class: 'sg-region-ttl' }, 'Release level'), el('span', { class: 'sg-region-sp' }), count];
  }
  const status = st?.status ?? null;
  let statusNode;
  if (status === 'planned') statusNode = badge('neutral', `locked — opens with ${g.release?.tag ?? 'its release'}`);
  else if (sg.passed) statusNode = badge('warning', 'passed — a session still sits here');
  else if (sg.gate?.total) statusNode = badge(sg.gate.done < sg.gate.total ? 'warning' : 'good', `gate open ${sg.gate.done}/${sg.gate.total}`);
  else statusNode = status ? badge('neutral', status) : null;
  return [chev,
    el('span', { class: 'sg-region-num mono', title: sg.kind === 'lane' ? 'a lane (runs beside the numbered stages)' : `stage ${st.ordinal}` }, sg.kind === 'lane' ? '∥' : String(st.ordinal)),
    el('a', { class: 'sg-region-ttl', href: `${goalHref(g)}/stages` }, st.title),
    statusNode,
    sg.passed || status === 'planned' ? null : gateStripNode(sg.gate),
    el('span', { class: 'sg-region-sp' }),
    count];
}

// --- change rows ---------------------------------------------------
// GET /api/changes?workspace= rows (changeId, status gated|landed, headSha, mergedTip, branch, sessionId,
// createdAt, attestation, task) -> { sessionId -> { change: the newest, more: how many others } }. A session
// with no row is simply absent: a running gate has no change yet and draws nothing.

function changesBySession(changes) {
  const out = new Map();
  if (!Array.isArray(changes)) return out;
  for (const c of changes) {
    if (!c?.sessionId || !c.changeId) continue;
    const slot = out.get(c.sessionId);
    if (!slot) { out.set(c.sessionId, { change: c, more: 0 }); continue; }
    slot.more += 1;
    if ((Date.parse(c.createdAt) || 0) > (Date.parse(slot.change.createdAt) || 0)) slot.change = c;
  }
  return out;
}

const shortSha = (sha) => String(sha ?? '').slice(0, 8);
const changeHref = (id) => `#/work/changes/${encodeURIComponent(id)}`;

// '✓ ga_e4b8 · full · 2,724' - null when the change carries no attestation (nothing is invented).
function attestationLine(a) {
  if (!a?.attestationId) return null;
  const parts = ['✓', a.attestationId];
  const tail = [a.scope, Number.isFinite(a.casesTotal) ? a.casesTotal.toLocaleString('en-US') : null].filter(Boolean);
  return [parts.join(' '), ...tail].join(' · ');
}

// --- org regions (pure DOM builders) ----------------------
// What a chart node's region carries besides its header (orgGroupHead): the glyph lines of a node over its cap or
// near / at its budget (a tinted frame, the header rule, a glyph line and a chip - never a fill or a bar),
// and, folded, one dot per session (a fold never hides a session that needs the user).

const orgNodesOf = (g) => (g.unassigned ? [...g.nodes, g.unassigned] : g.nodes);
const orgLevelsOf = (g) => [...new Set(g.nodes.map((n) => n.level ?? 0))].sort((a, b) => a - b);

// A folded dot reads the row's state from the one mapping (ui/sessionStateWords.js): sleeping and idle are states there.
const dotState = sessionState;

function orgNoteLine(kind, chipText, chipKind, text) {
  return el('div', { class: `sg-org-note sg-org-note-${kind}`, role: 'note' },
    el('span', { class: 'sg-org-note-glyph', 'aria-hidden': 'true' }, '⚠'),
    orgChip(chipText, chipKind, `${chipText} — ${text}`),
    el('span', { class: 'sg-org-note-text' }, text));
}

function orgNotes(n) {
  if (!n.node) return [];
  const out = [];
  if (n.over.cap) {
    const { held, max } = n.slots;
    out.push(orgNoteLine('over', `over cap +${held - max}`, 'crit',
      `${held} hold a slot of maxLive ${max}. Nothing is stopped; no further launch on this node until fewer than ${max} do.`));
  }
  if (n.budget && n.over.warn) {
    const b = n.budget;
    const words = `Σ ${fmtTokens(b.used)} of ${fmtTokens(b.limit)} tokens today (${b.pct} %)${b.per === 'session' ? ', the busiest session' : ''}`;
    out.push(n.over.refuse
      ? orgNoteLine('refuse', 'budget reached', 'crit', `${words} — at the refuse share: launches under this node are refused.`)
      : orgNoteLine('warn', 'near budget', 'warn', `${words} — past the warn share.`));
  }
  return out;
}

function orgDots(n) {
  return el('div', { class: 'sg-org-dots', role: 'list', 'aria-label': `${sessionWord(n.entries.length)} folded` },
    n.entries.map((e) => {
      const state = dotState(e.row);
      const title = e.row.title || e.row.sessionId;
      return el('a', {
        class: `sg-org-dot sg-org-dot-${state}`, role: 'listitem', href: `#/orchestrator/${encodeURIComponent(e.row.sessionId)}`,
        title: `${title} — ${stateWord(state)}`, 'aria-label': `${title} — ${stateWord(state)}`,
      });
    }));
}

// What a region's header block prints, as one string: the block is rebuilt only when it changed (a poll that changed
// nothing keeps the chevron button, its focus and every tooltip).
function orgRegionSignature(item, needs) {
  const { n, folded, titleOf } = item;
  return JSON.stringify([n.node, n.counts, n.slots, n.budget, n.over, n.entries.length, folded, needs,
    n.node ? [titleOf(n.node.reportsTo), titleOf(n.node.launchNeedsOkFrom)] : null,
    folded ? n.entries.map((e) => [e.row.sessionId, dotState(e.row), e.row.title]) : null]);
}

// --- title lines ----------------------------
// ROLE · item on the card's one title line: two spans, the separator is style.css's (GRAPH-V3 block).
function titleSpans(role, item) {
  return [el('span', { class: 'sg-ttl-role' }, role), el('span', { class: 'sg-ttl-item' }, item)];
}

// The full text as the second line under the title row (one truncated line + the tooltip).
// card() builds head > title-row first, so the line goes right after it.
function addFullLine(cardNode, text) {
  const head = cardNode.childNodes[0];
  const titleRow = head?.childNodes?.[0];
  if (!text || !titleRow) return;
  head.insertBefore(el('div', { class: 'sg-ttl-full', title: text }, text), titleRow.nextSibling);
}

// --- the component -----------------------------------------------------

// `hooks` = { onPick(sessionId), picked() } turns the card's click into a PICK that the host shares with
// its Peek card (one pick for the page, ?pick= in the address); "Expand turns" on the card then unfolds it. The graph only marks
// the picked card (mark(), a class — no relayout, pan and zoom stay) and says which sessions it draws, in what order (ids()).
// Without hooks the graph is what it always was: a click on a card unfolds it.
export function createSessionGraph(ctx, hooks = null) {
  const expandedSessions = new Set();
  const expandedTurns = new Set(); // `${sessionId}:${turnIndex}`
  // lineage heads whose chain (rotated predecessors,
  // carried on the collapsed row's `lineage`) is shown inside the card.
  const expandedChains = new Set();
  const outlineState = new Map(); // sessionId -> {status:'loading'|'ready'|'error', data?, error?}
  const questionsCache = new Map(); // workspaceSlug -> Promise<question rows>

  let latestRows = [];
  let nodesById = new Map();
  let rootIds = [];

  // Graph x releases. `groups` is boardGroups.groupByRelease's output
  // (null = today's graph, nothing below runs). Fold state lives here, like
  // expandedSessions, so it survives every update(); a key is a group key.
  let groups = null;
  let train = '';
  let bands = null; // grouped layout model, rebuilt with the tree
  let regionItems = [];
  let changeMap = new Map(); // sessionId -> { change, more }; empty = no change card anywhere
  let primaryBranch = 'primary';
  const collapsedReleases = new Set();
  const collapsedStages = new Set();
  const regions = regionLayer();

  // Group by org chart. `orgGroups` is boardOrgGroups.groupByOrg's output for this graph's rows (null = not the org
  // layout; nothing org below runs and no storage is read). `orgModel` is the layout model rebuilt with the tree: per
  // chart its line, its user band, its node regions by level and its Unassigned band. Folds are NodeGroup keys kept in
  // localStorage (per browser), read once, the first time an org layout is drawn.
  let orgGroups = null;
  let orgModel = null;
  let orgFolds = null;
  let orgFitted = null; // null = not tried; else { transform, scale }: the view the fit left (transform null = the user had moved the canvas), scale its zoom
  // `orgEdges` is the spawn-edge model the last buildTree() made for the org layout (empty in
  // every other layout): one entry per (lead, worker) drawn. `orgPicked` is the session whose own edges are drawn in the
  // accent: the session card last activated in the org layout (the Graph has no other pick). null = none.
  let orgEdges = [];
  let orgPicked = null;

  const hint = el('span', { class: 'hint' });
  const caption = el('p', { class: 'muted sg-caption' }, hooks ? 'Drag to pan, scroll or pinch to zoom · click a card to pick it · Expand turns unfolds it.' : 'Drag to pan, scroll or pinch to zoom · click a card to expand.');
  const emptyNotice = el('p', { class: 'muted', hidden: true }, 'No sessions here yet.');

  const { viewport, world, edgesSvg, cardsLayer } = graphCanvas();
  // The band headers are click targets too; bindPanZoom's pointer-capture click
  // recovery must reach their __onActivate as it does a card's.
  const panZoom = bindPanZoom(viewport, world, { activateSelector: '.sg-node[role="button"], .sg-region-h[role="button"]' });

  const observed = new Set();
  const ro = new ResizeObserver(() => relayout());

  // The Sessions card is the graph's card-system root (CARDS_V2_CLASSES, the hook for a view
  // not on panelPage); style.css's V2-BASE section 'GRAPH-CARD-LADDER' paints it as the one framed canvas.
  // No title line inside the card — its host draws the header above it (orchestratorBoard.js's headedPanel) and
  // takes `hint` (the session count) for that header's summary.
  // Where the Peek card stands over the canvas while the board's graph is expanded (the board puts it here and takes it
  // away; hidden otherwise). A sibling of the canvas, not inside it: a press or a wheel on the card never pans or zooms the canvas.
  // Only a graph made with the board's hooks (onExpand) has the slot; a graph without them is DOM-identical to what it always was.
  const peekSlot = hooks?.onExpand ? el('div', { class: 'sg-peek-slot', hidden: true }) : null;
  if (peekSlot) peekSlot.hidden = true;
  const element = el('div', { class: `card sg-root-card ${CARDS_V2_CLASSES}` },
    caption,
    viewport,
    emptyNotice,
    ...(peekSlot ? [peekSlot] : []));

  // --- expansion / data fetch ----------------------------------------------

  function toggleSessionExpand(sessionId) {
    if (expandedSessions.has(sessionId)) expandedSessions.delete(sessionId);
    else { expandedSessions.add(sessionId); ensureOutline(sessionId); }
    rebuildTree();
  }

  function ensureOutline(sessionId) {
    const state = outlineState.get(sessionId);
    if (state && state.status !== 'error') return;
    outlineState.set(sessionId, { status: 'loading' });
    api.get(`/api/agent-sessions/${encodeURIComponent(sessionId)}/outline`)
      .then((data) => { outlineState.set(sessionId, { status: 'ready', data }); rebuildTree(); })
      .catch((e) => { outlineState.set(sessionId, { status: 'error', error: e }); rebuildTree(); });
  }

  function toggleChainExpand(sessionId) {
    if (expandedChains.has(sessionId)) expandedChains.delete(sessionId);
    else expandedChains.add(sessionId);
    rebuildTree();
  }

  function toggleTurnExpand(key) {
    if (expandedTurns.has(key)) expandedTurns.delete(key);
    else expandedTurns.add(key);
    rebuildTree();
  }

  function toggleFold(set, key) {
    if (set.has(key)) set.delete(key);
    else set.add(key);
    rebuildTree();
  }

  function toggleOrgFold(key) {
    if (!orgFolds) orgFolds = loadOrgFolds();
    if (orgFolds.has(key)) orgFolds.delete(key);
    else orgFolds.add(key);
    saveOrgFolds(orgFolds);
    rebuildTree();
  }

  function fetchWorkspaceQuestions(workspaceSlug) {
    if (!questionsCache.has(workspaceSlug)) {
      questionsCache.set(workspaceSlug, api.get(`/api/work/questions?workspace=${encodeURIComponent(workspaceSlug)}`)
        .catch((e) => { questionsCache.delete(workspaceSlug); throw e; }));
    }
    return questionsCache.get(workspaceSlug);
  }

  // Question nodes carry only {id,title,status} from the outline route (the
  // route's own comment: it places raised_by questions into a turn, never
  // fetches their full body/options/proposals) — click opens the SAME
  // interactive card workQuestions.js/workPlanDetail.js use everywhere else
  // (workQuestionCard.js), fetched fresh via the one list route that
  // exists (GET /api/work/questions?workspace=, no single-question GET
  // route today — a real gap, flagged rather than routed around with a
  // client-side reconstruction that would drift from the real shape).
  function openQuestionModal(question, workspaceSlug) {
    const isAdmin = Boolean(ctx.state?.me?.isAdmin);
    const slot = el('div', {}, loading('Loading question…'));
    openModal(question.title || 'Question', slot);
    function draw(qq) {
      const node = qq.status === 'answered' ? answeredQuestionNode(qq, isAdmin, applyRow)
        : qq.status === 'withdrawn' ? withdrawnQuestionNode(qq, isAdmin, applyRow)
          : openQuestionNode(qq, isAdmin, applyRow);
      replace(slot, el('ul', { class: 'question-list' }, node));
    }
    function applyRow(updated) { draw(updated); }
    fetchWorkspaceQuestions(workspaceSlug)
      .then((list) => {
        const qq = list.find((row) => row.question_id === question.id);
        if (!qq) { replace(slot, notice('warning', 'This question could not be loaded — it may have moved.')); return; }
        draw(qq);
      })
      .catch((e) => replace(slot, errorNotice(e)));
  }

  // --- tree building --------------------------------------------------------

  function buildTree(rows, groupsIn = null, orgIn = null) {
    // The roots/childrenOf
    // derivation used to be computed inline here; it now lives in
    // sessionTree.js's buildSessionTree() so orchestratorBar.js's compact
    // bar can group leads/workers the exact same way instead of a second,
    // possibly-drifting version. buildSessionTree()
    // builds a REAL recursive tree (any depth), not a depth-2-capped
    // one — this function now walks it recursively too, below.
    const treeEntries = groupsIn || orgIn ? null : buildSessionTree(rows);

    const nodesMap = new Map();
    const order = []; // parent always pushed before its own children
    function addNode(node) {
      nodesMap.set(node.id, node);
      order.push(node);
      return node;
    }

    // Turn/leaf columns aren't known until every session node's own depth
    // has been walked (see TURN_COLUMN/LEAF_COLUMN below), so building
    // happens in two passes: this first pass creates every session (+
    // change) node (columns already final — a session's column IS its
    // depth) and just RECORDS where each one's own turns should attach
    // (`turnTargets`), without creating any turn/leaf nodes yet.
    let maxSessionColumn = 0;
    const turnTargets = []; // { ownerRow, intoChildren }[]

    // `org` (the org layout only, else null): where the chart puts this session - { onNode, bound, reason, leadId,
    // workers } - every session is a root of its node's region there.
    function addEntry(entry, depth, isTop, org = null) {
      maxSessionColumn = Math.max(maxSessionColumn, depth);
      const sessionId = `s:${entry.row.sessionId}`;
      const children = [];
      addNode({
        id: sessionId, kind: 'session', column: depth, children,
        row: entry.row, isRoot: isTop, workerCount: org ? org.workers : entry.children.length,
        // Grouped only: a root whose lead sits in ANOTHER group (boardGroups
        // re-roots it) says so with a chip. null otherwise.
        leadId: org ? org.leadId : groupsIn && isTop ? (entry.row.parentSessionId ?? entry.row.spawnedBySessionId ?? null) : null,
        org,
      });
      // The binding is FOLDED: no provider/model node any more — the
      // 'harness · model · effort' binding is one line inside every session card (sessionCardBuild),
      // so a root loses one card, one edge and the row it reserved.
      // The change this session owns (change.session_id) hangs at depth+1, before its workers and turns.
      const owned = changeMap.get(entry.row.sessionId);
      if (owned) {
        const changeId = `c:${owned.change.changeId}`;
        addNode({ id: changeId, kind: 'change', column: depth + 1, children: [], change: owned.change, more: owned.more });
        children.push(changeId);
      }
      for (const child of entry.children) children.push(addEntry(child, depth + 1, false));
      // Every session — root or however deep a worker — gets its own
      // turns appended into its OWN children array, same as before; just
      // deferred to pass 2 now since the column they land in depends on
      // the deepest session column anywhere in this render, not a fixed 2.
      turnTargets.push({ ownerRow: entry.row, intoChildren: children });
      return sessionId;
    }

    let roots_;
    let bandModel = null;
    let orgModelOut = null;
    const orgEdgesOut = [];
    if (orgIn) {
      // Chart -> level column -> node region, in boardOrgGroups order (chart order). A session is a root of its node's
      // region: the layout places it by its node, never under its lead. Its lead is named by the '↑ lead' chip and, when
      // both sit on a node of the same chart, joined to it by a spawn edge (below). A folded node keeps its header
      // and draws no card.
      roots_ = [];
      const workers = new Map(); // sessionId -> how many sessions on screen it leads (the 'N workers' chip, as ever)
      for (const g of orgIn) for (const n of orgNodesOf(g)) for (const e of n.entries) if (e.leadId) workers.set(e.leadId, (workers.get(e.leadId) ?? 0) + 1);
      orgModelOut = orgIn.map((g) => {
        const titles = new Map((g.document?.nodes ?? []).map((n) => [n.id, n.title || n.id]));
        const titleOf = (id) => titles.get(id) ?? (id === g.user?.id ? (g.user.principal || id) : id);
        const seat = new Map(); // sessionId -> the region of this chart it sits in
        const region = (n) => {
          const folded = !n.empty && orgFolds.has(n.key);
          const ids = folded ? [] : n.entries.map((e) => addEntry({ row: e.row, children: [] }, 0, true, {
            onNode: Boolean(n.node), bound: e.bound !== false, reason: e.reason ?? '', leadId: e.leadId ?? null,
            workers: workers.get(e.row.sessionId) ?? 0, group: g, nodeId: n.node?.id ?? null, // The Assign control's chart
          }));
          roots_.push(...ids);
          const item = { key: `on:${n.key}`, type: 'node', g, n, titleOf, folded, rootIds: ids };
          for (const e of n.entries) seat.set(e.row.sessionId, item);
          return item;
        };
        const model = {
          line: { key: `ol:${g.key}`, type: 'line', g },
          user: g.user ? { key: `ou:${g.key}`, type: 'user', g } : null,
          columns: orgLevelsOf(g).map((level) => ({ level, regions: g.nodes.filter((n) => (n.level ?? 0) === level).map(region) })),
          unassigned: g.unassigned ? region(g.unassigned) : null,
        };
        // Spawn edges: one per (lead, worker) where BOTH sit on a node of this chart. An end whose node is folded
        // is that node's header, and edges are merged by their two ends: a folded node gets ONE edge per lead,
        // and a lead folded away with its worker in the same node gets none. A session in Unassigned draws no edge at
        // either end (its chip names the launcher: the edge would cut across every column), nor does one whose lead sits
        // in another chart's block. `pairs` keeps the (lead, worker) ids an edge stands for.
        const end = (item, sessionId) => (item.folded ? { key: `r:${item.n.key}`, region: item } : { key: `s:${sessionId}`, nodeId: `s:${sessionId}` });
        const merged = new Map();
        for (const col of model.columns) {
          for (const item of col.regions) {
            for (const e of item.n.entries) {
              const leadSeat = e.leadId ? seat.get(e.leadId) : null;
              if (!leadSeat?.n.node) continue;
              const from = end(leadSeat, e.leadId);
              const to = end(item, e.row.sessionId);
              if (from.key === to.key) continue;
              const id = `org:${from.key}->${to.key}`;
              let edge = merged.get(id);
              if (!edge) {
                edge = { id, org: true, from, to, pairs: [] };
                merged.set(id, edge);
                orgEdgesOut.push(edge);
              }
              edge.pairs.push([e.leadId, e.row.sessionId]);
            }
          }
        }
        return model;
      });
    } else if (groupsIn) {
      // Release -> stage bands, in boardGroups order. A stage's entries are
      // rebuilt into a lead/worker tree INSIDE the stage (a worker whose lead
      // is elsewhere is its own root there); a folded release/stage keeps its
      // header and draws no session. Node ids stay `s:<sessionId>` - a row is
      // in exactly one group.
      roots_ = [];
      bandModel = groupsIn.map((g) => {
        const rel = { key: `rel:${g.key}`, type: 'release', g, collapsed: collapsedReleases.has(g.key) };
        const stageModels = [];
        if (!rel.collapsed) {
          for (const sg of g.stages) {
            const stageItem = {
              key: `st:${sg.key}`, type: 'stage', g, sg, collapsed: collapsedStages.has(sg.key),
              flat: sg.kind === 'level' && !g.release, // the No-release group is one flat list
            };
            const ids = stageItem.collapsed ? [] : buildSessionTree(sg.entries.map((e) => e.row)).map((entry) => addEntry(entry, 0, true));
            roots_.push(...ids);
            const text = stageItem.collapsed ? '' : stageNoticeText(sg);
            stageModels.push({ item: stageItem, rootIds: ids, notice: text ? { key: `nt:${sg.key}`, type: 'notice', text, needs: Boolean(sg.idle) } : null });
          }
        }
        return { rel, stages: stageModels };
      });
    } else {
      roots_ = treeEntries.map((entry) => addEntry(entry, 0, true));
    }

    // Pass 2 — turns share ONE lane, one column past the deepest session
    // column anywhere in this render; leaves share the lane one past that.
    // (the old floor `Math.max(maxSessionColumn, 1)` existed
    // because column 1 always held a root's provider node; with the
    // binding folded into the session card there is no such node, so a
    // lone standalone session's turns sit right next to it in column 1
    // instead of past an empty column. A change card at depth+1 shares
    // that lane — both are children of the session, stacked.)
    const TURN_COLUMN = maxSessionColumn + 1;
    const LEAF_COLUMN = maxSessionColumn + 2;

    // Appends turn (and, for an expanded turn, its own leaf) node ids onto
    // `intoChildren`, for whichever session (any depth) owns them.
    function appendTurns(ownerRow, intoChildren) {
      if (!expandedSessions.has(ownerRow.sessionId)) return;
      const state = outlineState.get(ownerRow.sessionId);
      if (!state || state.status === 'loading') {
        const id = `status:${ownerRow.sessionId}`;
        addNode({ id, kind: 'status', column: TURN_COLUMN, children: [], text: 'Loading turns…' });
        intoChildren.push(id);
        return;
      }
      if (state.status === 'error') {
        const id = `status:${ownerRow.sessionId}`;
        addNode({ id, kind: 'status', column: TURN_COLUMN, children: [], text: `Couldn't load turns — ${friendlyMessage(state.error)}`, isError: true });
        intoChildren.push(id);
        return;
      }
      const turns = state.data.turns ?? [];
      if (!turns.length) {
        const id = `status:${ownerRow.sessionId}`;
        addNode({ id, kind: 'status', column: TURN_COLUMN, children: [], text: 'No turns recorded yet.' });
        intoChildren.push(id);
        return;
      }
      for (const turn of turns) {
        const turnId = `t:${ownerRow.sessionId}:${turn.index}`;
        const turnKey = `${ownerRow.sessionId}:${turn.index}`;
        const turnChildren = [];
        addNode({ id: turnId, kind: 'turn', column: TURN_COLUMN, children: turnChildren, turn, turnKey, ownerRow });
        intoChildren.push(turnId);
        if (expandedTurns.has(turnKey)) {
          (turn.groups ?? []).forEach((group, gi) => {
            const leafId = `g:${ownerRow.sessionId}:${turn.index}:${gi}`;
            const kind = group.calls > 1 ? 'group' : (group.files?.length ? 'files' : 'call');
            addNode({ id: leafId, kind, column: LEAF_COLUMN, children: [], group });
            turnChildren.push(leafId);
          });
          (turn.questions ?? []).forEach((question) => {
            const leafId = `q:${question.id}`;
            addNode({ id: leafId, kind: 'question', column: LEAF_COLUMN, children: [], question, workspaceSlug: ownerRow.workspaceSlug });
            turnChildren.push(leafId);
          });
        }
      }
    }

    for (const { ownerRow, intoChildren } of turnTargets) appendTurns(ownerRow, intoChildren);

    return { nodesById: nodesMap, rootIds: roots_, order, bandModel, orgModel: orgModelOut, orgEdges: orgEdgesOut };
  }

  // --- card content builders (closures over toggle*/openQuestionModal) -----

  function sessionCardBuild(n) {
    const row = n.row;
    const state = sessionState(row);
    // The title line is ROLE · short item (one line), the full
    // title the second line and the tooltip.
    const fullTitle = row.title || row.sessionId;
    const role = roleWord(row);
    // On a chart node the region header says the role, so the card drops the role word (the item alone); in
    // Unassigned, where no header says it, the card keeps it.
    const item = shortItem(fullTitle, row.role ? role : '');
    const titleLink = el('a', { href: `#/orchestrator/${encodeURIComponent(row.sessionId)}`, title: fullTitle },
      n.org?.onNode ? el('span', { class: 'sg-ttl-item' }, item) : titleSpans(role, item));
    const chips = [];
    let unboundChip = null; // The chip an assign rewrites
    chips.push(chip(stateWord(state), { tone: stateTone(state) })); // The word and its tone come from the one mapping
    // A sleeper says how many wake events wait for it (sleptAt + the count in the tooltip).
    if (row.status === 'sleeping') {
      const ready = Number(row.readyEventCount) || 0;
      chips.push(el('span', { class: 'chip chip-p0 sg-sleep-chip', title: sleepSummary(row) }, ready > 0 ? `${ready} ready` : 'asleep'));
    }
    // No longer isRoot-only — a nested worker can have its own workers
    // now too (real depth, not the old cap), and should show the same
    // at-a-glance count its parent would have.
    if (n.workerCount) chips.push(chip(`${n.workerCount} worker${n.workerCount === 1 ? '' : 's'}`, { tone: 'neutral', dot: false }));
    if (typeof row.turnCount === 'number') chips.push(chip(`${row.turnCount} turn${row.turnCount === 1 ? '' : 's'}`, { tone: 'neutral', dot: false }));
    const qChip = questionChip(row.openQuestionCount);
    if (qChip) chips.push(qChip);
    if (n.leadId) {
      const lead = latestRows.find((r) => r.sessionId === n.leadId);
      const leadRole = lead ? roleWord(lead) : '';
      chips.push(el('span', {
        class: 'chip chip-p0 sg-lead-chip',
        title: `its lead sits ${n.org ? 'on another chart node' : 'in another stage'} - drawn as a root here${lead?.title ? ` — ${lead.title}` : ''}`,
      }, `↑ lead ${lead ? `${leadRole} · ${shortItem(lead.title || lead.sessionId, lead.role ? leadRole : '')}` : n.leadId}`));
    }
    if (n.org) {
      // A session launched before the chart sits on the node the daemon counts it on, and says so.
      // The card gets an Assign control (below), and once a Maintainer
      // assigned it the chip reads the node's name; a card bound at launch stays as it was.
      if (n.org.onNode && !n.org.bound) {
        unboundChip = el('span', { class: 'chip chip-p0 sg-org-unbound-chip', title: 'unbound — launched before the chart: the launch gate counts it on this node' }, 'unbound');
        chips.push(unboundChip);
      } else if (n.org.onNode && row.orgBoundBy) {
        chips.push(el('span', { class: 'chip chip-p0 sg-org-bound-chip', title: `assigned to this node${row.orgBoundAt ? ` ${fmtAgo(row.orgBoundAt)}` : ''} by ${row.orgBoundBy}` },
          boundChipText(n.org.group?.document, row.orgNode)));
      }
      const warnings = Array.isArray(row.chartWarnings) ? row.chartWarnings.filter((w) => typeof w === 'string' && w) : [];
      if (warnings.length) {
        chips.push(el('span', { class: 'chip chip-p2 sg-org-warn-chip', title: `launched with a chart warning — ${warnings.join(' · ')}` },
          warnings.some((w) => /maxLive/.test(w)) ? 'over cap' : `${warnings.length} chart warning${warnings.length === 1 ? '' : 's'}`));
      }
    }
    // One card per lineage: the card IS the head; the
    // "iteration N" chip is a real button that opens the chain of earlier
    // iterations in the card body (links only — every action stays on the head).
    const lineage = row.lineage && (row.lineage.iteration > 1 || row.lineage.predecessors.length) ? row.lineage : null;
    const chainOpen = Boolean(lineage) && expandedChains.has(row.sessionId);
    if (lineage) {
      chips.push(el('button', {
        class: 'chip chip-p0 sg-lineage-chip' + (chainOpen ? ' open' : ''), type: 'button',
        'aria-expanded': chainOpen ? 'true' : 'false',
        title: chainOpen ? 'Hide the earlier iterations' : 'Show the earlier iterations (context rotations)',
        onclick: (ev) => { ev.preventDefault(); ev.stopPropagation(); toggleChainExpand(row.sessionId); },
      }, `iteration ${lineage.iteration}`, chainOpen ? ' ▴' : ' ▾'));
    }
    const expanded = expandedSessions.has(row.sessionId);
    const cardNode = card({
      icon: 'terminal',
      title: titleLink,
      chips: chips.filter(Boolean),
      body: [el('span', { class: 'muted' },
        fmtAgo(row.updatedAt),
        typeof row.toolCallCount === 'number' ? ` · ${row.toolCallCount} tool call${row.toolCallCount === 1 ? '' : 's'}` : ''),
      wakeButton(row, api), // null unless the session sleeps
      chainOpen
        ? el('ul', { class: 'sg-lineage-chain' }, lineage.predecessors.map((p) => el('li', {},
          el('a', { href: `#/orchestrator/${encodeURIComponent(p.sessionId)}` }, `iteration ${p.rotationIteration ?? '?'}`),
          el('span', { class: 'muted' }, ` · ${p.status} · ${fmtAgo(p.updatedAt)}`))))
        : null],
      foot: hooks ? expandButton(row.sessionId, expanded) : el('span', { class: 'muted sg-expand-hint' }, expanded ? 'Collapse ▴' : 'Expand turns ▾'),
      variant: 'tile',
    });
    addFullLine(cardNode, fullTitle);
    // §7 FOLDED: the binding (harness · model · effort) is one muted line under the chips — the
    // provider node is not created (buildTree), so every session card carries its own.
    const binding = bindingParts(row);
    const head = cardNode.childNodes[0];
    const bindingLine = el('div', { class: 'sg-binding' }, el('b', {}, binding.harness),
      binding.rest.length ? ` · ${binding.rest.join(' · ')}` : null);
    cardNode.insertBefore(bindingLine, head?.nextSibling ?? null);
    // A card in Unassigned says why it is there (one line, the full text in its title).
    if (n.org?.reason) cardNode.insertBefore(el('div', { class: 'sg-org-reason', title: n.org.reason }, `⚠ ${n.org.reason}`), bindingLine.nextSibling);
    // An unbound card's Assign control; after a 200 the chip reads the node's name until the next poll redraws it.
    if (unboundChip) {
      const g = n.org.group;
      const control = assignControl({
        row, doc: g?.document, workspace: g?.workspaceSlug, chart: g?.chart?.name, countedNode: n.org.nodeId,
        post: (path, body) => api.post(path, body), messageOf: friendlyMessage,
        onBound: (answer) => {
          unboundChip.className = 'chip chip-p0 sg-org-bound-chip';
          unboundChip.title = 'assigned to this node just now';
          replace(unboundChip, boundChipText(g?.document, answer?.orgNode));
        },
      });
      if (control) cardNode.insertBefore(el('div', { class: 'sg-org-assign-line' }, control), bindingLine.nextSibling);
    }
    // In the org layout the card last activated is the picked one (its spawn edges are drawn in the accent).
    // With a host's pick hooks a click picks (in every layout) and the picked card carries the mark; the unfolding is the
    // card's "Expand turns" button.
    if (hooks) {
      return {
        cardNode, className: `sg-node-state-${state}${isPicked(row.sessionId) ? ' sg-node-picked' : ''}${row.endedDim ? ' sg-node-ended-dim' : ''}`,
        onActivate: () => hooks.onPick?.(row.sessionId),
      };
    }
    if (n.org) {
      return {
        cardNode, className: `sg-node-state-${state}${orgPicked === row.sessionId ? ' sg-node-picked' : ''}${row.endedDim ? ' sg-node-ended-dim' : ''}`,
        onActivate: () => { orgPicked = row.sessionId; toggleSessionExpand(row.sessionId); },
      };
    }
    return { cardNode, className: `sg-node-state-${state}${row.endedDim ? ' sg-node-ended-dim' : ''}`, onActivate: () => toggleSessionExpand(row.sessionId) };
  }

  const isPicked = (sessionId) => hooks?.picked?.() === sessionId;

  // "Expand turns ▾" / "Collapse ▴" as a real button of the card's foot. The canvas captures the pointer on every
  // press (bindPanZoom), which would re-target the click that follows to the canvas: a press on this button is kept from it, so
  // its native click arrives (the same as the org header's button, createOrgItemEl).
  function expandButton(sessionId, expanded) {
    return el('button', {
      class: 'sg-expand-hint sg-expand-btn', type: 'button', 'aria-expanded': expanded ? 'true' : 'false',
      title: expanded ? 'Fold the turns of this session' : 'Unfold the newest turns of this session',
      onpointerdown: (ev) => ev.stopPropagation(),
      onclick: (ev) => { ev.preventDefault(); ev.stopPropagation(); toggleSessionExpand(sessionId); },
    }, expanded ? 'Collapse ▴' : 'Expand turns ▾');
  }

  function changeCardBuild(n) {
    const c = n.change;
    const landed = c.status === 'landed';
    const href = changeHref(c.changeId);
    const titleText = `${c.changeId}${c.task?.title ? ` · ${c.task.title}` : ''}`;
    // 'Change · ch_8f09' on the title line, the task title the second line.
    const title = el('a', { href, title: titleText }, titleSpans('Change', c.changeId));
    const chips = [chip(landed ? 'landed' : 'gated', { tone: landed ? 'good' : 'info' })];
    const mergedSame = landed && c.mergedTip && c.mergedTip === c.headSha;
    if (c.headSha && !mergedSame) chips.push(el('span', { class: 'chip chip-p0 mono sg-change-sha', title: `head ${c.headSha}` }, shortSha(c.headSha)));
    if (landed && c.mergedTip) chips.push(el('span', { class: 'chip chip-p0 mono sg-change-sha sg-change-merged', title: `merged tip ${c.mergedTip}` }, `merged ${shortSha(c.mergedTip)}`));
    const att = attestationLine(c.attestation);
    if (att) chips.push(el('span', { class: 'chip chip-p0 sg-change-att', title: `gate attestation ${c.attestation.attestationId}` }, att));
    if (n.more) chips.push(el('span', { class: 'chip chip-p0 sg-change-more', title: `${n.more} older change${n.more === 1 ? '' : 's'} on this session` }, `+${n.more}`));
    const cardNode = card({
      title: el('span', { class: 'sg-change-title' }, el('span', { class: 'sg-change-ico', 'aria-hidden': 'true' }, '±'), title),
      chips,
      body: landed && c.branch ? el('span', { class: 'muted' }, `${c.branch} → ${primaryBranch} · ff-only`) : null,
      variant: 'tile',
    });
    addFullLine(cardNode, c.task?.title ?? '');
    return { cardNode, className: `sg-node-change-${landed ? 'landed' : 'gated'}`, onActivate: () => { navigateHash(href); } };
  }

  function turnCardBuild(n) {
    const t = n.turn;
    const expanded = expandedTurns.has(n.turnKey);
    const label = t.label || `Turn ${t.index + 1}`;
    const openQuestions = (t.questions ?? []).filter((q) => q.status === 'open').length;
    const chips = [chip(`${t.toolCalls ?? 0} tool call${(t.toolCalls ?? 0) === 1 ? '' : 's'}`, { tone: 'neutral', dot: false })];
    const qChip = questionChip(openQuestions, { title: `${openQuestions} open question(s) in this turn` });
    if (qChip) chips.push(qChip);
    const cardNode = card({
      icon: 'history',
      title: truncateTail(label, 60),
      chips,
      foot: el('span', { class: 'muted sg-expand-hint' }, expanded ? 'Hide details ▴' : 'Show details ▾'),
      variant: 'tile',
    });
    return { cardNode, className: openQuestions ? 'sg-node-has-question' : '', onActivate: () => toggleTurnExpand(n.turnKey) };
  }

  function groupCardBuild(n) {
    const g = n.group;
    const fileCount = g.files?.length ?? 0;
    const cardNode = card({
      icon: 'code',
      title: g.tool,
      body: `${g.calls} call${g.calls === 1 ? '' : 's'} · ${fileCount} file${fileCount === 1 ? '' : 's'}`,
      variant: 'tile',
    });
    return { cardNode, className: '', accentTool: toolFamily(g.tool), onActivate: null };
  }

  function filesCardBuild(n) {
    const g = n.group;
    const files = g.files ?? [];
    const cardNode = card({
      icon: 'folder',
      title: g.tool,
      body: el('div', {},
        files.slice(0, 3).map((f) => el('div', { class: 'mono sg-file-line' }, truncateTail(f))),
        files.length > 3 ? el('div', { class: 'muted' }, `+${files.length - 3} more`) : null),
      variant: 'tile',
    });
    return { cardNode, className: '', accentTool: toolFamily(g.tool), onActivate: null };
  }

  function callCardBuild(n) {
    const g = n.group;
    // The outline route's own group aggregate is {tool, calls, files} —
    // no raw tool_use INPUT (that lives only in the live transcript
    // stream/window, a different route) — so a single non-file call
    // (e.g. Bash) can only be labelled honestly by tool name + count here,
    // not a fabricated command preview.
    const cardNode = card({ icon: 'code', title: g.tool, body: el('span', { class: 'muted' }, `${g.calls} call`), variant: 'tile' });
    return { cardNode, className: '', accentTool: toolFamily(g.tool), onActivate: null };
  }

  function questionCardBuild(n) {
    const q = n.question;
    const open = q.status === 'open';
    const cardNode = card({
      icon: 'help',
      title: q.title,
      chips: [badge(open ? 'warning' : q.status === 'answered' ? 'good' : 'neutral', q.status)],
      variant: 'tile',
    });
    return { cardNode, className: open ? 'sg-node-state-needs-you' : '', onActivate: () => openQuestionModal(q, n.workspaceSlug) };
  }

  function statusCardBuild(n) {
    const cardNode = card({ body: el('span', { class: 'muted' }, n.text), variant: 'tile' });
    return { cardNode, className: n.isError ? 'sg-node-error' : '', onActivate: null };
  }

  const BUILDERS = {
    session: sessionCardBuild,
    change: changeCardBuild,
    turn: turnCardBuild,
    group: groupCardBuild,
    files: filesCardBuild,
    call: callCardBuild,
    question: questionCardBuild,
    status: statusCardBuild,
  };

  function applyNode(elNode, n) {
    const { cardNode, className, onActivate, accentTool } = BUILDERS[n.kind](n);
    elNode.className = `sg-node sg-node-${n.kind}${className ? ' ' + className : ''}${cardNode.className ? ' ' + cardNode.className : ''}`;
    replace(elNode, ...cardNode.childNodes);
    if (accentTool) elNode.style.setProperty('--tool-accent', `var(--tool-${accentTool})`);
    else elNode.style.removeProperty('--tool-accent');
    if (hooks && n.kind === 'session') elNode.dataset.sessionId = n.row.sessionId; // Which session a card is (the pick's mark, the scenarios)
    elNode.__onActivate = onActivate;
    if (onActivate) { elNode.tabIndex = 0; elNode.setAttribute('role', 'button'); }
    else { elNode.removeAttribute('tabindex'); elNode.removeAttribute('role'); }
  }

  function createNodeEl(n) {
    const elNode = document.createElement('div');
    // __onActivate is read INDIRECTLY at click/keydown time (never
    // captured into the closure directly) so a later applyNode() call
    // (the update() path below, same node id reused across a rebuild) can
    // swap in a fresh callback — e.g. a session's expand toggle needs to
    // flip from "expand" to "collapse" without this listener going stale.
    elNode.addEventListener('click', (e) => {
      if (e.target.closest('a, button')) return; // real inner link/button wins, card()'s own onClick convention
      elNode.__onActivate?.();
    });
    elNode.addEventListener('keydown', (e) => {
      if (hooks && e.target !== elNode && e.target.closest?.('a, button')) return; // Enter on the card's own button presses it
      if ((e.key === 'Enter' || e.key === ' ') && elNode.__onActivate) { e.preventDefault(); elNode.__onActivate(); }
    });
    applyNode(elNode, n);
    return elNode;
  }

  // --- render pipeline -------------------------------------------------------

  // One end of a spawn edge as a box - a card where it was laid out, or the header block of a folded region
  // (relayoutOrg records it).
  function orgEndBox(end) {
    if (end.region) return end.region.box;
    const n = nodesById.get(end.nodeId);
    return { x: n.x, y: n.y, w: n.el?.offsetWidth || 0, h: n.el?.offsetHeight || 0 };
  }

  // The picked session's own edges: it is the lead or the worker of one of the pairs the edge stands for (the mock-up's rule).
  const inPickedLane = (edge) => orgPicked !== null && edge.pairs.some(([lead, worker]) => lead === orgPicked || worker === orgPicked);

  // Faint by default, the accent for the picked session's - both are style.css classes (the GRAPH-BY-ORG block): a spawn
  // edge carries no stroke of its own, unlike the state-coloured edges of a delegation tree.
  function updateOrgEdgePath(path, edge) {
    path.setAttribute('d', orgEdgePath(orgEndBox(edge.from), orgEndBox(edge.to)));
    path.setAttribute('class', `sg-edge sg-edge-org${edge.from.region || edge.to.region ? ' sg-edge-org-fold' : ''}${inPickedLane(edge) ? ' sg-edge-org-lane' : ''}`);
  }

  function buildOrgEdgePath(edge) {
    const path = document.createElementNS(SVG_NS, 'path');
    updateOrgEdgePath(path, edge);
    return path;
  }

  function drawEdges() {
    const edges = [];
    for (const n of nodesById.values()) {
      for (const cid of n.children) edges.push({ id: `${n.id}->${cid}`, parent: n, child: nodesById.get(cid) });
    }
    if (!orgEdges.length) {
      reconcileChildren(edgesSvg, edges, (e) => e.id, { create: buildEdgePath, update: updateEdgePath });
      return;
    }
    // The org layout: the faint spawn edges first, a card's own edges (to its turns) over them, the picked session's last.
    const list = [...orgEdges.filter((e) => !inPickedLane(e)), ...edges, ...orgEdges.filter(inPickedLane)];
    reconcileChildren(edgesSvg, list, (e) => e.id, {
      create: (e) => (e.org ? buildOrgEdgePath(e) : buildEdgePath(e)),
      update: (path, e) => (e.org ? updateOrgEdgePath(path, e) : updateEdgePath(path, e)),
    });
  }

  function relayout() {
    if (orgModel) { relayoutOrg(); return; }
    if (bands) { relayoutBands(); return; }
    if (!nodesById.size) return;
    const { width, height } = layoutLayers(nodesById, rootIds, { columnGap: COLUMN_GAP, rowGap: ROW_GAP, rootGap: ROOT_GAP });
    const w = Math.max(1, Math.round(width));
    const h = Math.max(1, Math.round(height));
    edgesSvg.setAttribute('viewBox', `0 0 ${w} ${h}`);
    edgesSvg.setAttribute('width', String(w));
    edgesSvg.setAttribute('height', String(h));
    cardsLayer.style.width = `${w}px`;
    cardsLayer.style.height = `${h}px`;
    for (const n of nodesById.values()) {
      n.el.style.left = `${n.x}px`;
      n.el.style.top = `${n.y}px`;
    }
    drawEdges();
  }

  // --- release -> stage bands (grouped only) -------------------------------

  function paintRegion(node, item) {
    item.el = node;
    item.head = node.__head ?? null;
    if (item.type === 'notice') {
      node.className = `sg-region-notice${item.needs ? ' sg-region-notice-needs' : ''}`;
      node.textContent = item.text;
      return;
    }
    const head = node.__head;
    if (item.type === 'release') {
      const g = item.g;
      node.className = `sg-region sg-region-release${g.release ? '' : ' sg-region-none'}${item.collapsed ? ' sg-region-collapsed' : ''}`;
      replace(head, ...releaseHeaderContent(item, train));
      head.__onActivate = () => toggleFold(collapsedReleases, g.key);
    } else {
      const { sg } = item;
      node.className = `sg-region sg-region-stage${sg.idle ? ' sg-region-idle' : ''}${sg.kind === 'lane' ? ' sg-region-lane' : ''}`
        + `${sg.kind === 'level' ? ' sg-region-level' : ''}${sg.stage?.status === 'planned' ? ' sg-region-locked' : ''}`
        + `${sg.passed ? ' sg-region-passed' : ''}${item.collapsed ? ' sg-region-collapsed' : ''}`;
      replace(head, ...stageHeaderContent(item));
      head.__onActivate = () => toggleFold(collapsedStages, sg.key);
    }
    head.setAttribute('aria-expanded', item.collapsed ? 'false' : 'true');
    head.setAttribute('title', item.collapsed ? 'Unfold' : 'Fold');
  }

  function createRegionEl(item) {
    const node = document.createElement('div');
    if (item.type !== 'notice') {
      const head = document.createElement('div');
      head.className = 'sg-region-h';
      head.tabIndex = 0;
      head.setAttribute('role', 'button');
      // Same indirect __onActivate convention as the cards: a click on the
      // header's own link wins (it navigates), anything else folds.
      head.addEventListener('click', (e) => {
        if (e.target.closest('a, button')) return;
        head.__onActivate?.();
      });
      head.addEventListener('keydown', (e) => {
        if ((e.key === 'Enter' || e.key === ' ') && e.target === head && head.__onActivate) { e.preventDefault(); head.__onActivate(); }
      });
      node.appendChild(head);
      node.__head = head;
    }
    paintRegion(node, item);
    return node;
  }

  // Mount (or drop) the band layer and bring its elements in line with the
  // bands the last buildTree() produced. groups null leaves the DOM as it was.
  function syncRegions() {
    // The org layout marks the world, so style.css lets a click through the cards layer to a region header.
    // (className as a string: the mark is put on and taken off without leaving a trace in the class list.)
    const marked = world.className.split(' ').includes('sg-world-org');
    if (orgModel && !marked) world.className = `${world.className} sg-world-org`;
    else if (!orgModel && marked) world.className = world.className.split(' ').filter((c) => c && c !== 'sg-world-org').join(' ');
    if (orgModel) { syncOrgRegions(); return; }
    if (!bands) {
      if (regionItems.length) replace(regions.element);
      regionItems = [];
      regions.detach();
      return;
    }
    regions.attach(world);
    const items = [];
    for (const b of bands) {
      items.push(b.rel);
      for (const s of b.stages) {
        if (!s.item.flat) items.push(s.item);
        if (s.notice) items.push(s.notice);
      }
    }
    regionItems = items;
    reconcileChildren(regions.element, items, (i) => i.key, { create: createRegionEl, update: paintRegion });
  }

  // Stacks release band -> stage bands -> roots (at an indent) from MEASURED
  // header/notice heights and card sizes, the same way layoutLayers measures
  // cards. Column x comes from layoutLayers over ALL nodes, so every stage
  // shares the session tree's columns; only y is per band.
  function relayoutBands() {
    const xo = REGION_INDENT * 2 + REGION_PAD;
    const layoutOpts = { columnGap: COLUMN_GAP, rowGap: ROW_GAP, rootGap: ROOT_GAP, xOffset: xo };
    const dry = layoutLayers(nodesById, [], layoutOpts);
    // A stage band spans REGION_INDENT .. width - REGION_PAD and its cards start at xo, so the band keeps the SAME
    // inner margin right of its right-most card as left of its first one (xo - REGION_INDENT). The width is not just
    // the cards' right edge + REGION_PAD, which would put the band's right border exactly on that edge.
    const width = Math.max(Math.round(dry.width + (xo - REGION_INDENT) + REGION_PAD), REGION_MIN_WIDTH);
    const headH = (item) => item.head?.offsetHeight || 0;
    const put = (elNode, left, top, w) => {
      elNode.style.left = `${left}px`;
      elNode.style.top = `${top}px`;
      if (w != null) elNode.style.width = `${w}px`;
    };
    let y = 0;
    for (const b of bands) {
      const relTop = y;
      put(b.rel.el, 0, y, width);
      y += headH(b.rel) + REGION_HDR_GAP;
      for (const s of b.stages) {
        const stTop = y;
        if (!s.item.flat) {
          put(s.item.el, REGION_INDENT, y, width - REGION_INDENT - REGION_PAD);
          y += headH(s.item) + REGION_HDR_GAP;
        }
        if (s.notice) {
          put(s.notice.el, xo, y, null);
          y += (s.notice.el.offsetHeight || 0) + REGION_HDR_GAP;
        }
        const bottom = s.rootIds.length
          ? layoutLayers(nodesById, s.rootIds, { ...layoutOpts, yStart: y }).height
          : y - REGION_HDR_GAP;
        y = bottom + REGION_PAD;
        if (!s.item.flat) s.item.el.style.height = `${y - stTop}px`;
        y += REGION_STAGE_GAP;
      }
      const inner = b.stages.length ? y - REGION_STAGE_GAP : y - REGION_HDR_GAP;
      b.rel.el.style.height = `${inner - relTop + REGION_PAD / 2}px`;
      y = inner + REGION_PAD / 2 + REGION_RELEASE_GAP;
    }
    const w = Math.max(1, Math.round(width));
    const h = Math.max(1, Math.round(bands.length ? y - REGION_RELEASE_GAP : 0));
    edgesSvg.setAttribute('viewBox', `0 0 ${w} ${h}`);
    edgesSvg.setAttribute('width', String(w));
    edgesSvg.setAttribute('height', String(h));
    cardsLayer.style.width = `${w}px`;
    cardsLayer.style.height = `${h}px`;
    for (const n of nodesById.values()) {
      n.el.style.left = `${n.x}px`;
      n.el.style.top = `${n.y}px`;
    }
    drawEdges();
  }

  // --- chart node regions (org layout only) -------------------

  function paintOrgItem(node, item) {
    item.el = node;
    const paintWhenChanged = (slot, signature, build) => {
      if (slot.__sig === signature) return;
      slot.__sig = signature;
      replace(slot, build());
    };
    if (item.type === 'line') {
      const g = item.g;
      node.className = 'sg-org-line';
      paintWhenChanged(node, JSON.stringify([g.workspaceSlug, g.chart?.name, g.chart?.latestRevision, g.document?.enforcement ?? g.chart?.enforcement, g.count]),
        () => orgChartLine(g));
      item.head = node;
      return;
    }
    if (item.type === 'user') {
      node.className = 'sg-org-user';
      paintWhenChanged(node, JSON.stringify(item.g.user ?? null), () => orgUserBand(item.g) ?? []);
      item.head = node;
      return;
    }
    const { n, folded, titleOf } = item;
    const needs = n.entries.filter((e) => sessionNeedsYou(e.row)).length;
    node.className = ['sg-org-region', n.node ? '' : 'sg-org-unassigned', n.empty ? 'sg-org-empty' : '', folded ? 'sg-org-folded' : '',
      n.over.cap ? 'sg-org-over' : '', n.over.refuse ? 'sg-org-refuse' : n.over.warn ? 'sg-org-warn' : ''].filter(Boolean).join(' ');
    node.dataset.node = n.node ? n.node.id : 'unassigned';
    if (n.level != null) node.dataset.level = String(n.level);
    else delete node.dataset.level;
    const top = node.__top;
    paintWhenChanged(top, orgRegionSignature(item, needs), () => [
      orgGroupHead(n, { folded, needs, titleOf, onToggle: n.empty ? null : () => toggleOrgFold(n.key), inertMark: false }), // An empty node has no fold, so no chevron
      ...orgNotes(n),
      folded ? orgDots(n) : null,
    ]);
    top.__onToggle = n.empty ? null : () => toggleOrgFold(n.key);
    item.head = top;
  }

  function createOrgItemEl(item) {
    const node = document.createElement('div');
    if (item.type === 'node') {
      const top = document.createElement('div');
      top.className = 'sg-org-top';
      // The canvas captures the pointer on every press (bindPanZoom), which re-targets the click that follows to the
      // canvas: a press on the header's own button or link is kept from it, so their native click arrives.
      top.addEventListener('pointerdown', (e) => { if (e.target?.closest?.('a, button')) e.stopPropagation(); });
      // Enter / Space on the chevron fold here, not through the click the key would synthesise (the canvas drops a
      // click that lands far from the last press, and a key's click carries no position).
      top.addEventListener('keydown', (e) => {
        if ((e.key === 'Enter' || e.key === ' ') && top.__onToggle && e.target?.closest?.('.org-ghead-chev')) { e.preventDefault(); top.__onToggle(); }
      });
      node.appendChild(top);
      node.__top = top;
    } else {
      node.addEventListener('pointerdown', (e) => { if (e.target?.closest?.('a, button')) e.stopPropagation(); });
    }
    paintOrgItem(node, item);
    return node;
  }

  function syncOrgRegions() {
    regions.attach(world);
    const items = [];
    for (const c of orgModel) {
      items.push(c.line);
      if (c.user) items.push(c.user);
      for (const col of c.columns) items.push(...col.regions);
      if (c.unassigned) items.push(c.unassigned);
    }
    regionItems = items;
    reconcileChildren(regions.element, items, (i) => i.key, { create: createOrgItemEl, update: paintOrgItem });
  }

  // Columns by chart level. Per chart: the chart line and the user band across the top, one column per level holding
  // that level's nodes in chart order (Implementer over Senior Implementer), Unassigned a band across the bottom.
  // A region is as wide as its column, a column as wide as its widest region; a region's cards are laid out by
  // layoutLayers over that region's own nodes, so a card opened into its turns widens its region (and the column)
  // instead of running into the next one. Cards keep ORG_PAD to the region's border on the left, the right and below.
  function relayoutOrg() {
    const gaps = { columnGap: COLUMN_GAP, rowGap: ROW_GAP, rootGap: ORG_CARD_GAP };
    const heightOf = (elNode) => elNode?.offsetHeight || 0;
    // A region's header block with the region's own top and bottom border (border-box): what a region with no card is
    // tall, and where the cards of one with cards may start.
    const blockOf = (r) => heightOf(r.head) + Math.max(0, (r.el.offsetHeight || 0) - (r.el.clientHeight || 0));
    const put = (elNode, left, top, w) => {
      elNode.style.left = `${left}px`;
      elNode.style.top = `${top}px`;
      elNode.style.width = `${w}px`;
    };
    // The cards of `ids` with everything hanging off them, measured on their own.
    const chunk = (ids) => {
      const map = new Map();
      const add = (id) => { const node = nodesById.get(id); map.set(id, node); node.children.forEach(add); };
      ids.forEach(add);
      const dry = layoutLayers(map, ids, gaps);
      return { ids, map, w: dry.width, h: dry.height };
    };
    const place = (ch, x, y) => layoutLayers(ch.map, ch.ids, { ...gaps, xOffset: x, yStart: y }).height;

    let y = 0;
    let total = 0;
    for (const c of orgModel) {
      for (const col of c.columns) {
        for (const r of col.regions) {
          r.chunks = [];
          for (let i = 0; i < r.rootIds.length; i += ORG_WRAP_AT) r.chunks.push(chunk(r.rootIds.slice(i, i + ORG_WRAP_AT)));
          r.inner = r.chunks.reduce((sum, ch, i) => sum + ch.w + (i ? ORG_SUBCOL_GAP : 0), 0);
        }
        col.width = Math.max(ORG_MIN_INNER, ...col.regions.map((r) => r.inner)) + 2 * ORG_PAD;
      }
      const una = c.unassigned;
      if (una) una.chunks = una.rootIds.map((id) => chunk([id]));
      const columnsWidth = c.columns.reduce((sum, col, i) => sum + col.width + (i ? ORG_COL_GAP : 0), 0);
      const width = Math.round(Math.max(columnsWidth, ORG_MIN_WIDTH, ...(una ? una.chunks.map((ch) => ch.w + 2 * ORG_PAD) : [])));

      put(c.line.el, 0, y, width);
      y += heightOf(c.line.el) + ORG_LINE_GAP;
      if (c.user) {
        put(c.user.el, 0, y, width);
        y += heightOf(c.user.el) + ORG_BAND_GAP;
      }
      let x = 0;
      let columnsBottom = y;
      for (const col of c.columns) {
        let top = y;
        for (const r of col.regions) {
          put(r.el, x, top, col.width); // the width first: the header block wraps inside it, then it is measured
          let bottom = top + blockOf(r);
          r.box = { x, y: top, w: col.width, h: bottom - top }; // the header block: where a spawn edge ends on a folded node
          if (r.chunks.length) {
            let cx = x + ORG_PAD;
            const cy = bottom + ORG_HDR_GAP;
            for (const ch of r.chunks) {
              bottom = Math.max(bottom, place(ch, cx, cy));
              cx += ch.w + ORG_SUBCOL_GAP;
            }
            bottom += ORG_PAD;
          }
          r.el.style.height = `${bottom - top}px`;
          top = bottom + ORG_NODE_GAP;
        }
        columnsBottom = Math.max(columnsBottom, top - ORG_NODE_GAP);
        x += col.width + ORG_COL_GAP;
      }
      y = columnsBottom;
      if (una) {
        // Unassigned: one band across the chart, its cards in rows from the left.
        const top = y + ORG_BAND_GAP;
        put(una.el, 0, top, width);
        let bottom = top + blockOf(una);
        let cx = ORG_PAD;
        let cy = bottom + ORG_HDR_GAP;
        let rowHeight = 0;
        for (const ch of una.chunks) {
          if (cx > ORG_PAD && cx + ch.w > width - ORG_PAD) {
            cx = ORG_PAD;
            cy += rowHeight + ORG_CARD_GAP;
            rowHeight = 0;
          }
          bottom = Math.max(bottom, place(ch, cx, cy));
          rowHeight = Math.max(rowHeight, ch.h);
          cx += ch.w + ORG_SUBCOL_GAP;
        }
        if (una.chunks.length) bottom += ORG_PAD;
        una.el.style.height = `${bottom - top}px`;
        y = bottom;
      }
      total = Math.max(total, width);
      y += ORG_CHART_GAP;
    }
    const w = Math.max(1, Math.round(total));
    const h = Math.max(1, Math.round(orgModel.length ? y - ORG_CHART_GAP : 0));
    edgesSvg.setAttribute('viewBox', `0 0 ${w} ${h}`);
    edgesSvg.setAttribute('width', String(w));
    edgesSvg.setAttribute('height', String(h));
    cardsLayer.style.width = `${w}px`;
    cardsLayer.style.height = `${h}px`;
    for (const n of nodesById.values()) {
      n.el.style.left = `${n.x}px`;
      n.el.style.top = `${n.y}px`;
    }
    drawEdges();
    fitOrg(w);
  }

  // The org layout is a whole chart, wider than a delegation tree: it OPENS fitted to the canvas's width when it does
  // not fit (never below ORG_FIT_FLOOR), the way the trail and the wiki tree open (views/trail.js). bindPanZoom keeps
  // its pan and zoom private, so the way in is its own wheel gesture about the canvas's corner. The user's own pan and
  // zoom are never touched: only a canvas at rest is fitted on entry, and afterwards only while the canvas still shows the
  // view the fit left. rows that arrive after the entry (the session poll) can make the drawing
  // wider — while the canvas is still at that view it is fitted again; it is never zoomed back in.
  function fitOrg(drawingWidth) {
    if (typeof WheelEvent === 'undefined' || !(viewport.clientWidth > 0)) return;
    if (orgFitted === null) {
      // Only a canvas at rest is fitted: one the user already moved keeps their view. "At rest" is read with a tolerance,
      // because a wheel event carries whole-pixel coordinates and so leaves a sub-pixel pan behind (seen in the browser run).
      const view = /^translate\((-?[\d.e+-]+)px, (-?[\d.e+-]+)px\) scale\((-?[\d.e+-]+)\)$/.exec(world.style.transform ?? '');
      const atRest = view && Math.abs(Number(view[1])) < 1 && Math.abs(Number(view[2])) < 1 && Math.abs(Number(view[3]) - 1) < 1e-3;
      orgFitted = { transform: atRest ? world.style.transform : null, scale: 1 };
    }
    // the user panned or zoomed since the entry / the last fit: their view stays
    if (orgFitted.transform === null || world.style.transform !== orgFitted.transform) return;
    const need = drawingWidth + 2 * (cardsLayer.offsetLeft || 0);
    const target = Math.max(ORG_FIT_FLOOR, Math.min(1, viewport.clientWidth / need));
    if (target >= orgFitted.scale - 1e-9) return;
    const rect = viewport.getBoundingClientRect();
    viewport.dispatchEvent(new WheelEvent('wheel', { deltaY: -Math.log(target / orgFitted.scale) / 0.0015, clientX: rect.left, clientY: rect.top, cancelable: true, bubbles: true }));
    orgFitted = { transform: world.style.transform, scale: target };
  }

  // Leaving the org layout: a canvas still at the opening fit goes back to 1:1 (the other groupings never open fitted).
  // The wheel back is the exact inverse of the one above (the same number, negated), so the zoom lands on 1.
  function unfitOrg() {
    const fitted = orgFitted;
    orgFitted = null;
    if (!fitted?.transform || fitted.scale === 1 || world.style.transform !== fitted.transform || typeof WheelEvent === 'undefined') return;
    const { scale } = fitted;
    const rect = viewport.getBoundingClientRect();
    viewport.dispatchEvent(new WheelEvent('wheel', { deltaY: Math.log(scale) / 0.0015, clientX: rect.left, clientY: rect.top, cancelable: true, bubbles: true }));
  }

  function rebuildTree() {
    const liveIds = new Set(latestRows.map((r) => r.sessionId));
    for (const id of [...expandedSessions]) if (!liveIds.has(id)) expandedSessions.delete(id);
    for (const key of [...expandedTurns]) if (!liveIds.has(key.slice(0, key.lastIndexOf(':')))) expandedTurns.delete(key);
    for (const id of [...outlineState.keys()]) if (!liveIds.has(id)) outlineState.delete(id);
    for (const id of [...expandedChains]) if (!liveIds.has(id)) expandedChains.delete(id);

    if (orgGroups && !orgFolds) orgFolds = loadOrgFolds();
    // The pick belongs to the org layout and to a session on screen.
    if (hooks) orgPicked = hooks.picked?.() ?? null; // The org layout's accent edges follow the page's pick
    if (!orgGroups || (orgPicked !== null && !liveIds.has(orgPicked))) orgPicked = null;
    const built = buildTree(latestRows, groups, orgGroups);
    nodesById = built.nodesById;
    rootIds = built.rootIds;
    bands = built.bandModel;
    if (orgModel && !built.orgModel) unfitOrg();
    orgModel = built.orgModel;
    orgEdges = built.orgEdges;
    syncRegions();

    reconcileChildren(cardsLayer, built.order, (n) => n.id, {
      create: (n) => { const elNode = createNodeEl(n); n.el = elNode; return elNode; },
      update: (elNode, n) => { n.el = elNode; applyNode(elNode, n); },
    });

    const liveEls = new Set(built.order.map((n) => n.el));
    for (const item of regionItems) if (item.head) liveEls.add(item.head); // band headers re-wrap on resize
    for (const elNode of observed) if (!liveEls.has(elNode)) { ro.unobserve(elNode); observed.delete(elNode); }
    for (const elNode of liveEls) if (!observed.has(elNode)) { ro.observe(elNode); observed.add(elNode); }

    // Measure+position immediately too (not JUST via the ResizeObserver
    // callback) — a freshly created card's offsetWidth/Height is already
    // correct the instant it's in the document, and waiting a whole extra
    // frame for RO's own first callback would flash every card stacked at
    // 0,0 for one paint. RO stays wired above for every LATER size change
    // this synchronous pass can't see coming (theme swap, font load,
    // window resize reflowing a wrapped title).
    relayout();
  }

  // opts = { groups, catalog, changes, train?, primary? }.
  // `groups` (and the optional `train` text for the open release) draws the
  // release bands; `catalog` is already folded into the groups. `changes` (the
  // /api/changes rows) draws one change card per owning session, independent of
  // groups; `primary` names the primary branch in a landed card's body. groups
  // null/absent = today's graph, changes null/absent = no change card.
  // `orgGroups` (boardOrgGroups.groupByOrg's output for these rows) draws the org layout instead: chart nodes
  // as regions in columns by chart level. It is exclusive with `groups` (`groups` wins when both are
  // given); null / absent / empty = not the org layout.
  function update(rows, opts = null) {
    latestRows = rows;
    groups = opts?.groups ?? null;
    orgGroups = !groups && opts?.orgGroups?.length ? opts.orgGroups : null;
    train = opts?.train ?? '';
    changeMap = changesBySession(opts?.changes);
    primaryBranch = opts?.primary || 'primary';
    const empty = rows.length === 0;
    hint.textContent = `${rows.length} session${rows.length === 1 ? '' : 's'}${orgGroups ? ` · ordered by ${[...new Set(orgGroups.map((g) => g.chart?.name).filter(Boolean))].join(', ')}` : ''}`;
    viewport.hidden = empty;
    caption.hidden = empty;
    emptyNotice.hidden = !empty;
    if (!empty) rebuildTree();
  }

  // The page's pick changed: mark the card (a class; no rebuild, so pan, zoom and the unfolded cards stay). The org
  // layout also draws the picked session's own edges in the accent, so it is drawn again (the canvas is not moved by that).
  function mark() {
    if (orgGroups) { rebuildTree(); return; }
    const id = hooks?.picked?.() ?? null;
    for (const n of nodesById.values()) if (n.kind === 'session' && n.el) n.el.classList.toggle('sg-node-picked', n.row.sessionId === id);
  }

  // The sessions this graph draws, in the order they are drawn (the Peek card's counter steps through them).
  function ids() {
    return [...nodesById.values()].filter((n) => n.kind === 'session').map((n) => n.row.sessionId);
  }

  // Fit — the whole drawing in the canvas (the mock-up's Fit: top-left, zoom the least of the two ratios, 20 % to 100 %).
  // In the by-organisation layout Fit shows the WHOLE chart at any canvas size, so its zoom
  // may go below the 20 % floor (ORG_FIT_MIN is only a guard against a degenerate size); the other layouts keep the floor.
  // The drawing's size is the cards layer's own (every layout sets it), plus the gutter the layer stands in.
  function fit() {
    const w = (parseFloat(cardsLayer.style.width) || 0) + 2 * (cardsLayer.offsetLeft || 0);
    const h = (parseFloat(cardsLayer.style.height) || 0) + 2 * (cardsLayer.offsetTop || 0);
    if (!(w > 0 && h > 0)) return;
    panZoom.fit(w, h, orgModel ? { floor: ORG_FIT_MIN } : undefined);
  }

  return { element, update, hint, mark, ids, fit, peekSlot, view: () => panZoom.view() };
}
