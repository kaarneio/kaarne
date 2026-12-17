// SPDX-License-Identifier: AGPL-3.0-or-later
// web/ui/chart.js — bars(), donut(), sparkline(): the kit's three chart
// primitives. Pure SVG built with createElementNS
// (dom.js's icon() and views/sessionGraph.js are the in-house precedents):
// no npm, no inline style, no innerHTML — every label is a text node, so
// agent-authored titles stay inert.
//
// COLOUR: never a literal here. A mark carries a tone class
// (`chart-tone-working`, `chart-tone-cat3`, ...) and style.css's KIT-CHARTS
// block maps each tone to a :root token (--state-working, --state-done,
// --state-needs-you, ... and the --tool-* family for the categorical set), so
// both themes follow the tokens' own light/dark values. Status tones are
// meaningful, not decorative: use `done`/`working`/`needs-you`/`failed` for
// what they say; `cat1`..`cat6` (or an omitted tone) is the categorical set,
// assigned by position and never generated past six.
//
// ACCESSIBILITY: each chart is a <figure> whose <svg> is role="img" with an
// aria-label, followed by a visually-hidden text summary ("12 added, 9
// finished in the last 14 days") and — for two or more series — a legend, so
// identity is never colour alone. Every mark/column carries an SVG <title>
// (the native hover tooltip); bars() also writes the tapped/hovered column's
// values into a readout line, since touch has no tooltip.
//
// Kit-only: imports only dom.js's el.

import { el } from '../dom.js';

const SVG_NS = 'http://www.w3.org/2000/svg';

export const STATUS_TONES = ['working', 'done', 'needs-you', 'failed', 'provider', 'muted'];
const CAT_COUNT = 6;
const TONES = new Set([...STATUS_TONES, ...Array.from({ length: CAT_COUNT }, (_, i) => `cat${i + 1}`)]);

// A tone name the stylesheet knows, else the categorical colour for that
// position — never a raw colour, never an unstyled mark.
function toneOf(tone, index) {
  return TONES.has(tone) ? tone : `cat${(index % CAT_COUNT) + 1}`;
}

// SVG elements need the SVG namespace, and their `className` is read-only, so
// this sets every attribute (class included) with setAttribute.
function svgEl(tag, attrs = {}, ...children) {
  const node = document.createElementNS(SVG_NS, tag);
  for (const [k, v] of Object.entries(attrs)) {
    if (v == null || v === false) continue;
    node.setAttribute(k, typeof v === 'number' ? round(v) : v);
  }
  for (const c of children.flat(Infinity)) {
    if (c == null || c === false) continue;
    node.append(c instanceof Node ? c : document.createTextNode(String(c)));
  }
  return node;
}

function round(n) { return Math.round(n * 100) / 100; }

// 12 -> "12", 2.5 -> "2.5", 1234.5678 -> "1234.57".
function fmt(n) { return String(round(Number(n) || 0)); }

const sum = (values) => values.reduce((a, b) => a + (Number(b) || 0), 0);

function figure(kind, label, svg, summary, legend = null) {
  return el('figure', { class: `chart chart-${kind}`, role: 'group', 'aria-label': label },
    svg,
    el('span', { class: 'visually-hidden' }, summary),
    legend);
}

function legendList(items) {
  return el('ul', { class: 'chart-legend' },
    items.map((it) => el('li', { class: 'chart-legend-item' },
      el('span', { class: `chart-swatch chart-tone-${it.tone}`, 'aria-hidden': 'true' }),
      el('span', { class: 'chart-legend-label' }, it.label),
      it.value != null ? el('span', { class: 'chart-legend-value' }, it.value) : null)));
}

// The smallest of 1, 2, 4, 6, 8, 10 (x 10^k) at or above `max`: a round top
// gridline, and an even one, so the middle gridline is a whole number too.
function niceMax(max) {
  if (!(max > 0)) return 1;
  const pow = 10 ** Math.floor(Math.log10(max));
  for (const m of [1, 2, 4, 6, 8, 10]) if (m * pow >= max) return m * pow;
  return 10 * pow;
}

// A bar with its data-end (the top) rounded to r and its baseline end square.
function barPath(x, y, w, h) {
  const r = Math.min(4, w / 2, h);
  return `M${round(x)} ${round(y + h)}V${round(y + r)}Q${round(x)} ${round(y)} ${round(x + r)} ${round(y)}`
    + `H${round(x + w - r)}Q${round(x + w)} ${round(y)} ${round(x + w)} ${round(y + r)}V${round(y + h)}Z`;
}

// --- bars ----------------------------------------------------------------------

const BARS_HINT = 'Tap a day for its numbers.';

// `w` is the DEFAULT viewBox width (used until the chart is laid out, and where
// there is no ResizeObserver). Once the figure is on the page bars() re-lays
// itself out at the figure's real pixel width (clamped to minW..w, since the
// svg's max-width is w): the viewBox then maps 1:1 to CSS pixels, so the 10px
// axis text of style.css stays 10px on screen instead of shrinking with the
// scale (a fixed 560-wide viewBox drew it at ~5.8px on a 390px phone).
const BARS = { w: 560, minW: 200, h: 190, left: 34, right: 6, top: 8, bottom: 24, maxBar: 14, gap: 2, maxXLabels: 7, xLabelPx: 36 };

// bars({series:[{label, values, tone}], labels, label, period, width}) — grouped
// columns, one group per x label, one thin bar per series. `label` names the
// chart for assistive tech; `period` finishes the text summary ("in the last
// 14 days"); `width` (optional) forces the viewBox width, skipping the
// measure-and-relayout. Tapping (or hovering) a column writes that day's values
// into a readout line under the chart — the SVG <title> tooltip has no touch.
export function bars({ series = [], labels = [], label = 'Bar chart', period = null, width = null } = {}) {
  const g = BARS;
  const n = Math.max(labels.length, ...series.map((s) => (s.values ?? []).length), 0);
  const prepared = series.map((s, i) => ({ label: s.label, values: s.values ?? [], tone: toneOf(s.tone, i) }));
  const top = niceMax(Math.max(0, ...prepared.flatMap((s) => s.values.map(Number))));
  const plotH = g.h - g.top - g.bottom;
  const baseY = g.top + plotH;
  const k = Math.max(prepared.length, 1);
  const clampW = (v) => Math.max(g.minW, Math.min(g.w, Math.floor(v))); // floor: scale stays >= 1, text never under 10px
  let vbW = width != null ? clampW(width) : g.w;
  let selected = -1;

  const describe = (i) => [labels[i] ?? '', ...prepared.map((s) => `${s.label} ${fmt(s.values[i] ?? 0)}`)].filter(Boolean).join(' · ');

  const svg = svgEl('svg', {
    class: 'chart-svg', viewBox: `0 0 ${vbW} ${g.h}`, role: 'img', 'aria-label': label, preserveAspectRatio: 'xMinYMid meet',
  });
  const readout = n ? el('p', { class: 'chart-readout muted small', 'aria-live': 'polite' }, BARS_HINT) : null;

  function layout() {
    const plotW = vbW - g.left - g.right;
    const colW = n ? plotW / n : plotW;
    const barW = Math.max(2, Math.min(g.maxBar, (colW * 0.7 - (k - 1) * g.gap) / k));
    const groupW = k * barW + (k - 1) * g.gap;

    const grid = [];
    const ticks = top > 1 && top % 2 === 0 ? [0, top / 2, top] : [0, top];
    for (const t of ticks) {
      const y = baseY - (t / top) * plotH;
      grid.push(svgEl('line', { class: t === 0 ? 'chart-baseline' : 'chart-grid', x1: g.left, x2: vbW - g.right, y1: y, y2: y }));
      grid.push(svgEl('text', { class: 'chart-axis-label', x: g.left - 6, y: y + 3.5, 'text-anchor': 'end' }, fmt(t)));
    }

    // Fewer labels when the plot is narrow: one per ~36px, never more than 7.
    const maxLabels = Math.max(2, Math.min(g.maxXLabels, Math.floor(plotW / g.xLabelPx)));
    const step = Math.max(1, Math.ceil(n / maxLabels));
    const columns = [];
    for (let i = 0; i < n; i += 1) {
      const colX = g.left + i * colW;
      const x0 = colX + (colW - groupW) / 2;
      const marks = [];
      prepared.forEach((s, si) => {
        const v = Number(s.values[i]) || 0;
        if (v <= 0) return;
        const h = Math.max(2, (v / top) * plotH);
        marks.push(svgEl('path', { class: `chart-bar chart-tone-${s.tone}`, d: barPath(x0 + si * (barW + g.gap), baseY - h, barW, h) }));
      });
      columns.push(svgEl('g', { class: 'chart-column' },
        svgEl('rect', { class: 'chart-hit', x: colX, y: g.top, width: colW, height: plotH }, svgEl('title', {}, describe(i))),
        marks));
      if (i % step === 0 && labels[i] != null) {
        columns.push(svgEl('text', { class: 'chart-axis-label chart-xlabel', x: colX + colW / 2, y: g.h - 7, 'text-anchor': 'middle' }, labels[i]));
      }
    }
    // The selected day: a pale full-height band behind the bars (tone muted,
    // via fill-opacity — no colour literal, no style attribute).
    const band = selected >= 0
      ? svgEl('rect', { class: 'chart-bar chart-tone-muted chart-selected', 'aria-hidden': 'true', 'fill-opacity': 0.18, x: g.left + selected * colW, y: g.top, width: colW, height: plotH })
      : null;
    svg.setAttribute('viewBox', `0 0 ${vbW} ${g.h}`);
    svg.replaceChildren(...[band, ...grid, ...columns].filter(Boolean));
  }

  // A pointer's x -> the column under it, in viewBox units (the svg may be drawn
  // at any scale).
  function indexAt(clientX) {
    const r = svg.getBoundingClientRect();
    const scale = r && r.width ? vbW / r.width : 1;
    const x = (Number(clientX) - (r?.left || 0)) * scale;
    const colW = (vbW - g.left - g.right) / n;
    const i = Math.floor((x - g.left) / colW);
    return i >= 0 && i < n ? i : -1;
  }
  function select(i) {
    if (!readout || i < 0 || i === selected) return;
    selected = i;
    readout.textContent = describe(i);
    layout();
  }
  if (readout) {
    svg.addEventListener('pointerdown', (e) => select(indexAt(e.clientX)));
    svg.addEventListener('pointermove', (e) => select(indexAt(e.clientX)));
  }

  layout();
  const totals = prepared.map((s) => `${fmt(sum(s.values))} ${s.label}`).join(', ');
  const summary = `${totals} ${period ?? `across ${n} ${n === 1 ? 'period' : 'periods'}`}`;
  const legend = prepared.length > 1 ? legendList(prepared.map((s) => ({ label: s.label, tone: s.tone }))) : null;
  const fig = figure('bars', label, svg, summary, legend);
  if (readout) fig.insertBefore(readout, legend ?? null);

  if (width == null && typeof ResizeObserver === 'function') {
    const ro = new ResizeObserver((entries) => {
      if (!fig.isConnected) { ro.disconnect(); return; }
      const w = entries[entries.length - 1]?.contentRect?.width;
      if (!(w > 0)) return;
      const next = clampW(w);
      if (next === vbW) return;
      vbW = next;
      layout();
    });
    ro.observe(fig);
  }
  return fig;
}

// --- donut ---------------------------------------------------------------------

const DONUT = { size: 120, r: 44, stroke: 14, gapPx: 2 };

function polar(r, deg) {
  const a = (deg * Math.PI) / 180;
  return [DONUT.size / 2 + r * Math.cos(a), DONUT.size / 2 + r * Math.sin(a)];
}

// Past six segments the tail folds into one muted "Other": a ninth hue would
// be invented, and a donut with nine slices is not readable anyway.
function foldSegments(segments) {
  const rows = segments.map((s, i) => ({ label: String(s.label), value: Math.max(0, Number(s.value) || 0), tone: toneOf(s.tone, i) }));
  if (rows.length <= CAT_COUNT) return rows;
  const rest = rows.slice(CAT_COUNT - 1);
  return [...rows.slice(0, CAT_COUNT - 1), { label: 'Other', value: sum(rest.map((r) => r.value)), tone: 'muted' }];
}

// donut(segments:[{label, value, tone}], {label}) — share of a whole. The
// centre shows the total; the legend carries each segment's value and share,
// so the arcs never need a colour to be told apart.
export function donut(segments = [], { label = 'Share by status' } = {}) {
  const rows = foldSegments(segments);
  const total = sum(rows.map((r) => r.value));
  const live = rows.filter((r) => r.value > 0);
  const { r, stroke, size } = DONUT;
  const gapDeg = live.length > 1 ? ((DONUT.gapPx / r) * 180) / Math.PI : 0;
  const arcs = [];
  let angle = -90;
  for (const row of live) {
    const pct = Math.round((row.value / total) * 100);
    const tip = svgEl('title', {}, `${row.label}: ${fmt(row.value)} (${pct}%)`);
    const span = (row.value / total) * 360;
    if (live.length === 1) {
      arcs.push(svgEl('circle', { class: `chart-arc chart-tone-${row.tone}`, cx: size / 2, cy: size / 2, r, 'stroke-width': stroke, fill: 'none' }, tip));
    } else {
      const a0 = angle + gapDeg / 2;
      const a1 = Math.max(a0 + 0.5, angle + span - gapDeg / 2);
      const [x0, y0] = polar(r, a0);
      const [x1, y1] = polar(r, a1);
      arcs.push(svgEl('path', {
        class: `chart-arc chart-tone-${row.tone}`, fill: 'none', 'stroke-width': stroke,
        d: `M${round(x0)} ${round(y0)}A${r} ${r} 0 ${a1 - a0 > 180 ? 1 : 0} 1 ${round(x1)} ${round(y1)}`,
      }, tip));
    }
    angle += span;
  }
  const svg = svgEl('svg', {
    class: 'chart-svg', viewBox: `0 0 ${size} ${size}`, role: 'img', 'aria-label': `${label}: ${fmt(total)} in total`,
  },
  svgEl('circle', { class: 'chart-donut-track', cx: size / 2, cy: size / 2, r, 'stroke-width': stroke, fill: 'none' }),
  arcs,
  svgEl('text', { class: 'chart-donut-total', x: size / 2, y: size / 2, 'text-anchor': 'middle', 'dominant-baseline': 'central' }, fmt(total)));
  const summary = rows.map((row) => `${fmt(row.value)} ${row.label}`).join(', ');
  const legend = legendList(rows.map((row) => ({
    label: row.label, tone: row.tone, value: total ? `${fmt(row.value)} · ${Math.round((row.value / total) * 100)}%` : fmt(row.value),
  })));
  return figure('donut', label, svg, summary, legend);
}

// --- sparkline -----------------------------------------------------------------

const SPARK = { w: 100, h: 28, pad: 3 };

// sparkline(values, {label, tone}) — a 2px line and a marker on the latest
// point, for stat tiles. Direction, not magnitude: no axis, so the text
// summary carries the actual numbers.
export function sparkline(values = [], { label = 'Trend', tone = null } = {}) {
  const vs = values.map((v) => Number(v) || 0);
  const t = toneOf(tone, 0);
  const lo = vs.length ? Math.min(...vs) : 0;
  const hi = vs.length ? Math.max(...vs) : 0;
  const { w, h, pad } = SPARK;
  const pts = vs.map((v, i) => [
    vs.length === 1 ? w / 2 : pad + (i * (w - 2 * pad)) / (vs.length - 1),
    hi === lo ? h / 2 : h - pad - ((v - lo) / (hi - lo)) * (h - 2 * pad),
  ]);
  const d = pts.map(([x, y], i) => `${i ? 'L' : 'M'}${round(x)} ${round(y)}`).join('');
  const last = pts[pts.length - 1];
  const svg = svgEl('svg', { class: 'chart-svg', viewBox: `0 0 ${w} ${h}`, role: 'img', 'aria-label': label },
    vs.length > 1 ? svgEl('path', { class: `chart-spark-line chart-tone-${t}`, d, fill: 'none' }) : null,
    last ? svgEl('circle', { class: `chart-spark-dot chart-tone-${t}`, cx: last[0], cy: last[1], r: 2.5 }) : null);
  const summary = vs.length
    ? `${label}: ${vs.length} points, from ${fmt(vs[0])} to ${fmt(vs[vs.length - 1])}, min ${fmt(lo)}, max ${fmt(hi)}`
    : `${label}: 0 points`;
  return figure('spark', label, svg, summary);
}
