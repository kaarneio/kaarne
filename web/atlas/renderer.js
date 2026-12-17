// SPDX-License-Identifier: AGPL-3.0-or-later
// Semantic atlas — WebGL renderer skeleton.
//
// WEBGL-FIRST FROM DAY ONE, NEVER DOM NODES. The comp's atlas is sluggish
// because it renders graph elements through the DOM/SVG path; WebGL graph
// renderers sustain 100k+ nodes at 60 fps in the same webview. This class
// is the seam that keeps that mistake unrepeatable: views/atlas.js hands it
// a plain {nodes, edges} object and never touches a graph element as
// markup.
//
// What is REAL here: a WebGL2 context, point-sprite nodes, line edges, a
// pan/zoom camera, DPR-aware resizing, and a render loop that stops itself
// when the canvas leaves the document (hash navigation replaces the view;
// nobody calls destroy() for us).
//
// What is SKELETON (the continuation points, in rough order of value):
//   - Data: runs on generated demo data. The /api/graph contract (wire
//     format, level-of-detail, pagination against a 2M-line graph) is an
//     open design question — the route is deliberately left out of
//     ApiRoutes.cpp until it has its own doc section. Do not invent it
//     here first.
//   - Layout: demo positions are precomputed; a real atlas wants
//     force-directed layout in a Worker (or GPGPU) streaming positions in.
//   - 3D: the camera is 2D on purpose — a bitloops-style 3D
//     atlas upgrades u_view from mat3 to mat4 + perspective without
//     changing the buffer layout (positions are already vec2-in-a-plane;
//     grow to vec3 when layout produces a third axis).
//
// ALSO REAL: theme-aware colors (read
// from the live CSS custom properties, re-read when data-theme flips),
// id-buffer picking (each node rendered with its index encoded as a color
// into an offscreen framebuffer, one readPixels per throttled mousemove —
// never CPU-iterating nodes), and a hover highlight drawn as a one-point
// drawArrays over the picked index.
//
// ALSO REAL: a persistent selection (setSelected),
// separate from hover, drawn in its own color/edge-buffer so a clicked
// node stays visibly marked after the pointer moves away — the seam
// views/atlas.js uses for its inline "immediate links" card.

const POINT_VS = `#version 300 es
in vec2 a_pos;
uniform mat3 u_view;
uniform float u_pointSize;
void main() {
  vec3 p = u_view * vec3(a_pos, 1.0);
  gl_Position = vec4(p.xy, 0.0, 1.0);
  gl_PointSize = u_pointSize;
}`;

const POINT_FS = `#version 300 es
precision mediump float;
uniform vec4 u_color;
out vec4 outColor;
void main() {
  // Round sprite: discard outside the unit circle of the point quad.
  vec2 c = gl_PointCoord * 2.0 - 1.0;
  if (dot(c, c) > 1.0) discard;
  outColor = u_color;
}`;

// The "spider web" complaint traced to the base pass drawing every edge at
// one uniform color/alpha regardless of weight, not to a real
// duplicate-edge or density bug, so
// a_alphaScale scales u_color's own alpha per-vertex, letting the base
// pass fade low-weight edges instead of drawing everything at the same
// flat 0.3. The highlight/selected passes below don't source this from a
// buffer — they leave the attribute array disabled and set a constant 1.0
// via vertexAttrib1f instead, so an emphasized edge is always fully
// visible regardless of its own weight.
const LINE_VS = `#version 300 es
in vec2 a_pos;
in float a_alphaScale;
uniform mat3 u_view;
out float v_alphaScale;
void main() {
  vec3 p = u_view * vec3(a_pos, 1.0);
  gl_Position = vec4(p.xy, 0.0, 1.0);
  v_alphaScale = a_alphaScale;
}`;

const LINE_FS = `#version 300 es
precision mediump float;
in float v_alphaScale;
uniform vec4 u_color;
out vec4 outColor;
void main() { outColor = vec4(u_color.rgb, u_color.a * v_alphaScale); }`;

// The picking pass: every node drawn with its index+1 encoded into RGB
// (index 0 must not collide with the cleared-to-black background, hence
// the +1). 24 bits = 16.7M nodes before this needs a second thought.
const PICK_VS = `#version 300 es
in vec2 a_pos;
in float a_id;
uniform mat3 u_view;
uniform float u_pointSize;
out vec3 v_idColor;
void main() {
  vec3 p = u_view * vec3(a_pos, 1.0);
  gl_Position = vec4(p.xy, 0.0, 1.0);
  gl_PointSize = u_pointSize;
  float id = a_id + 1.0;
  v_idColor = vec3(
    mod(id, 256.0),
    mod(floor(id / 256.0), 256.0),
    floor(id / 65536.0)) / 255.0;
}`;

const PICK_FS = `#version 300 es
precision mediump float;
in vec3 v_idColor;
out vec4 outColor;
void main() {
  // Square sprites on purpose — a slightly generous hit area makes hover
  // forgiving, and nobody sees the pick buffer.
  outColor = vec4(v_idColor, 1.0);
}`;

// Resolves a CSS custom property to RGBA floats via a scratch 2D canvas —
// normalizes any legal CSS color syntax without hand-parsing. Falls back
// when the variable is unset (e.g. the atlas rendered outside the app
// stylesheet).
function cssColor(variable, fallback) {
  const value = getComputedStyle(document.documentElement).getPropertyValue(variable).trim();
  if (!value) return fallback;
  const scratch = document.createElement('canvas');
  scratch.width = scratch.height = 1;
  const ctx = scratch.getContext('2d');
  ctx.fillStyle = value;
  ctx.fillRect(0, 0, 1, 1);
  const [r, g, b, a] = ctx.getImageData(0, 0, 1, 1).data;
  return [r / 255, g / 255, b / 255, a / 255];
}

function compile(gl, type, source) {
  const shader = gl.createShader(type);
  gl.shaderSource(shader, source);
  gl.compileShader(shader);
  if (!gl.getShaderParameter(shader, gl.COMPILE_STATUS)) {
    throw new Error('shader compile failed: ' + gl.getShaderInfoLog(shader));
  }
  return shader;
}

function link(gl, vsSource, fsSource) {
  const program = gl.createProgram();
  gl.attachShader(program, compile(gl, gl.VERTEX_SHADER, vsSource));
  gl.attachShader(program, compile(gl, gl.FRAGMENT_SHADER, fsSource));
  gl.linkProgram(program);
  if (!gl.getProgramParameter(program, gl.LINK_STATUS)) {
    throw new Error('program link failed: ' + gl.getProgramInfoLog(program));
  }
  return program;
}

export class AtlasRenderer {
  // Throws if WebGL2 is unavailable — the caller (views/atlas.js) shows
  // the honest fallback message; there is deliberately no DOM/canvas-2d
  // rendering path to fall back onto (see the file comment).
  constructor(canvas) {
    this.canvas = canvas;
    const gl = canvas.getContext('webgl2', { antialias: true, alpha: false });
    if (!gl) throw new Error('WebGL2 is not available in this browser/webview.');
    this.gl = gl;

    this.pointProgram = link(gl, POINT_VS, POINT_FS);
    this.lineProgram = link(gl, LINE_VS, LINE_FS);
    this.pickProgram = link(gl, PICK_VS, PICK_FS);
    this.nodeBuffer = gl.createBuffer();
    this.edgeBuffer = gl.createBuffer();
    this.edgeAlphaBuffer = gl.createBuffer(); // per-vertex alpha scale, base pass only
    this.idBuffer = gl.createBuffer();
    this.nodeCount = 0;
    this.edgeVertexCount = 0;

    // "connected lines highlighted": a small, dynamically
    // rebuilt buffer holding just the hovered node's own edges, drawn
    // OVER the normal edge pass in highlightColor. `edgeList`/`nodePositions`
    // are the plain-JS copies setGraph() already has on hand — GL buffers
    // aren't readable back, so recomputing the highlighted subset needs
    // its own JS-side source, not a re-read of edgeBuffer.
    this.highlightEdgeBuffer = gl.createBuffer();
    this.highlightEdgeVertexCount = 0;
    this.edgeList = [];
    this.nodePositions = [];

    // Highlighting above is wanted for non-mouse navigation too (not just
    // hover), so a SEPARATE, persistent
    // selection independent of hoveredIndex. Hover still gets its own
    // ephemeral ring (above); selectedIndex survives the pointer moving
    // away, which is exactly the point — a keyboard/touch user who can't
    // "hold a hover" still sees which node the inline card belongs to.
    // Own buffer/color so both can be visible at once without fighting
    // over highlightEdgeBuffer.
    this.selectedEdgeBuffer = gl.createBuffer();
    this.selectedEdgeVertexCount = 0;
    this.selectedIndex = null;

    // Offscreen id-buffer target for pick() — sized to the canvas in
    // resize(), rendered on demand (per throttled mousemove), never shown.
    this.pickFramebuffer = gl.createFramebuffer();
    this.pickTexture = gl.createTexture();
    this.hoveredIndex = null; // set by pick(); draw() highlights it
    this.onHover = null;      // caller-assigned: (indexOrNull) => void
    this.onNodeClick = null;  // caller-assigned: (index) => void
    this.onBackgroundClick = null; // caller-assigned: () => void — click that hit no node (closes the inline card)

    // Theme-aware palette, re-read when the app's data-theme attribute
    // flips (app.js's theme toggle) — the atlas must not stay a dark
    // island on a light page. Fallbacks match the dark theme.
    this.readThemeColors = () => {
      this.clearColor = cssColor('--page', [0.051, 0.051, 0.051, 1]);
      this.nodeColor = cssColor('--accent', [0.22, 0.53, 0.90, 1]);
      this.nodeColor[3] = 0.95;
      this.edgeColor = cssColor('--text-muted', [0.35, 0.38, 0.45, 1]);
      this.edgeColor[3] = 0.3;
      this.highlightColor = cssColor('--status-warning', [0.95, 0.7, 0.2, 1]);
      // Distinct from the hover highlight on purpose — a node can be both
      // hovered AND selected at once, and the two must read differently.
      this.selectedColor = cssColor('--status-info', [0.35, 0.66, 0.90, 1]);
    };
    this.readThemeColors();
    this.themeObserver = new MutationObserver(this.readThemeColors);
    this.themeObserver.observe(document.documentElement, { attributes: true, attributeFilter: ['data-theme'] });

    // World-space camera: `center` is the world point at the canvas
    // middle; `zoom` is pixels per world unit. Demo world coordinates are
    // roughly [-1000, 1000].
    this.camera = { x: 0, y: 0, zoom: 0.35 };

    this.running = false;
    this.dpr = window.devicePixelRatio || 1;
    this.resizeObserver = new ResizeObserver(() => this.resize());
    this.resizeObserver.observe(canvas);
    this.bindInput();
  }

  // nodes: [{x, y}], edges: [[fromIndex, toIndex, weight?]]. Uploads once;
  // the render loop never re-uploads static data. When live layout
  // arrives, switch to gl.DYNAMIC_DRAW and bufferSubData per frame.
  setGraph({ nodes, edges }) {
    const gl = this.gl;
    const positions = new Float32Array(nodes.length * 2);
    nodes.forEach((n, i) => { positions[i * 2] = n.x; positions[i * 2 + 1] = n.y; });
    gl.bindBuffer(gl.ARRAY_BUFFER, this.nodeBuffer);
    gl.bufferData(gl.ARRAY_BUFFER, positions, gl.STATIC_DRAW);
    this.nodeCount = nodes.length;

    const lines = new Float32Array(edges.length * 4);
    edges.forEach(([a, b], i) => {
      lines[i * 4] = nodes[a].x; lines[i * 4 + 1] = nodes[a].y;
      lines[i * 4 + 2] = nodes[b].x; lines[i * 4 + 3] = nodes[b].y;
    });
    gl.bindBuffer(gl.ARRAY_BUFFER, this.edgeBuffer);
    gl.bufferData(gl.ARRAY_BUFFER, lines, gl.STATIC_DRAW);
    this.edgeVertexCount = edges.length * 2;

    // weight-scaled alpha for the base edge pass: a
    // min-max normalize over THIS graph's own edges (a hub node's
    // max-degree-24 fan-out reads calmer against its own graph's range,
    // not some fixed global scale), floored at MIN_ALPHA_SCALE so a
    // low-weight edge fades rather than vanishing outright. Manual
    // min/max loops, not Math.min(...weights) — a spread call blows the
    // stack on a large enough edge list.
    const MIN_ALPHA_SCALE = 0.35;
    let minW = Infinity;
    let maxW = -Infinity;
    const weights = edges.map(([, , w]) => (typeof w === 'number' ? w : 1));
    for (const w of weights) {
      if (w < minW) minW = w;
      if (w > maxW) maxW = w;
    }
    const alphaScales = new Float32Array(edges.length * 2);
    for (let i = 0; i < weights.length; i++) {
      const scale = maxW > minW ? MIN_ALPHA_SCALE + ((weights[i] - minW) / (maxW - minW)) * (1 - MIN_ALPHA_SCALE) : 1;
      alphaScales[i * 2] = scale;
      alphaScales[i * 2 + 1] = scale;
    }
    gl.bindBuffer(gl.ARRAY_BUFFER, this.edgeAlphaBuffer);
    gl.bufferData(gl.ARRAY_BUFFER, alphaScales, gl.STATIC_DRAW);

    // Per-node index for the pick pass — a plain 0..n-1 ramp; the +1
    // background offset happens in the shader.
    const ids = new Float32Array(nodes.length);
    for (let i = 0; i < nodes.length; i++) ids[i] = i;
    gl.bindBuffer(gl.ARRAY_BUFFER, this.idBuffer);
    gl.bufferData(gl.ARRAY_BUFFER, ids, gl.STATIC_DRAW);

    // JS-side copies for updateHighlightEdges — a new graph invalidates
    // whatever was highlighted from the last one.
    this.edgeList = edges;
    this.nodePositions = nodes;
    this.highlightEdgeVertexCount = 0;
    // A new graph (repo switch, or drilling file <-> symbol level)
    // invalidates any prior selection too — the old index means nothing
    // against new node data, so the inline card the caller was showing
    // has to close along with it (views/atlas.js reads selectedIndex
    // going null as its own cue to clear the card).
    this.selectedIndex = null;
    this.selectedEdgeVertexCount = 0;
  }

  // Persists the highlight past hover ending. `index`
  // null clears the selection (used when the card is closed, or a new
  // graph is loaded). Rebuilds the selected node's own edge subset the
  // same way updateHighlightEdges does for hover, into its own buffer so
  // hover and selection can both be drawn in the same frame.
  setSelected(index) {
    const gl = this.gl;
    this.selectedIndex = index;
    if (index == null) {
      this.selectedEdgeVertexCount = 0;
      return;
    }
    const touching = this.edgeList.filter(([a, b]) => a === index || b === index);
    const lines = new Float32Array(touching.length * 4);
    touching.forEach(([a, b], i) => {
      const pa = this.nodePositions[a];
      const pb = this.nodePositions[b];
      lines[i * 4] = pa.x; lines[i * 4 + 1] = pa.y;
      lines[i * 4 + 2] = pb.x; lines[i * 4 + 3] = pb.y;
    });
    gl.bindBuffer(gl.ARRAY_BUFFER, this.selectedEdgeBuffer);
    gl.bufferData(gl.ARRAY_BUFFER, lines, gl.DYNAMIC_DRAW);
    this.selectedEdgeVertexCount = touching.length * 2;
  }

  // Rebuilds the small highlighted-edges buffer for whichever
  // node is hovered (null clears it). Called from the hover pick handler,
  // not every frame: hover changes rarely relative to the render loop, and
  // a node's own edge count is small (in+out degree), so this stays cheap
  // even though it re-uploads a tiny buffer each time.
  updateHighlightEdges(index) {
    const gl = this.gl;
    if (index == null) {
      this.highlightEdgeVertexCount = 0;
      return;
    }
    const touching = this.edgeList.filter(([a, b]) => a === index || b === index);
    const lines = new Float32Array(touching.length * 4);
    touching.forEach(([a, b], i) => {
      const pa = this.nodePositions[a];
      const pb = this.nodePositions[b];
      lines[i * 4] = pa.x; lines[i * 4 + 1] = pa.y;
      lines[i * 4 + 2] = pb.x; lines[i * 4 + 3] = pb.y;
    });
    gl.bindBuffer(gl.ARRAY_BUFFER, this.highlightEdgeBuffer);
    gl.bufferData(gl.ARRAY_BUFFER, lines, gl.DYNAMIC_DRAW);
    this.highlightEdgeVertexCount = touching.length * 2;
  }

  start() {
    this.running = true;
    this.resize();
    // A pre-existing race surfaced while testing the click-through:
    // views/atlas.js calls start() while the canvas still
    // sits in a detached viewNode (app.js only appends it to the document
    // after render() resolves), so the very first frame could see
    // `canvas.isConnected === false` before attachment ever happened — not
    // because of navigation, just because attachment hasn't happened YET.
    // Treating that the same as "navigated away" called destroy() and
    // nulled `gl` while loadRepo()'s awaited fetch was still in flight, so
    // its subsequent setGraph() call threw on a null gl. The actual
    // shutdown signal is a canvas that WAS connected and no longer is.
    let everConnected = false;
    const frame = () => {
      if (!this.running) { this.destroy(); return; }
      if (this.canvas.isConnected) everConnected = true;
      else if (everConnected) { this.destroy(); return; }
      this.draw();
      requestAnimationFrame(frame);
    };
    requestAnimationFrame(frame);
  }

  destroy() {
    if (!this.running && !this.gl) return;
    this.running = false;
    this.resizeObserver.disconnect();
    this.themeObserver.disconnect();
    const lose = this.gl.getExtension('WEBGL_lose_context');
    if (lose) lose.loseContext();
    this.gl = null;
  }

  resize() {
    if (!this.gl) return;
    this.dpr = window.devicePixelRatio || 1;
    const w = Math.max(1, Math.round(this.canvas.clientWidth * this.dpr));
    const h = Math.max(1, Math.round(this.canvas.clientHeight * this.dpr));
    if (this.canvas.width !== w || this.canvas.height !== h) {
      this.canvas.width = w;
      this.canvas.height = h;
      // Keep the pick target the same size as the visible canvas so a
      // screen pixel maps 1:1 onto an id-buffer pixel.
      const gl = this.gl;
      gl.bindTexture(gl.TEXTURE_2D, this.pickTexture);
      gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, w, h, 0, gl.RGBA, gl.UNSIGNED_BYTE, null);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.NEAREST);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.NEAREST);
      gl.bindFramebuffer(gl.FRAMEBUFFER, this.pickFramebuffer);
      gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, this.pickTexture, 0);
      gl.bindFramebuffer(gl.FRAMEBUFFER, null);
    }
  }

  // Column-major mat3 taking world coordinates to clip space: scale by
  // zoom (pixels per world unit) into device pixels, then to clip. The
  // 3D upgrade replaces exactly this function (mat4 + perspective).
  viewMatrix() {
    const sx = (2 * this.camera.zoom * this.dpr) / this.canvas.width;
    const sy = (2 * this.camera.zoom * this.dpr) / this.canvas.height;
    return new Float32Array([
      sx, 0, 0,
      0, sy, 0,
      -this.camera.x * sx, -this.camera.y * sy, 1,
    ]);
  }

  pointSize() {
    return Math.max(2, Math.min(14, 6 * this.camera.zoom)) * this.dpr;
  }

  draw() {
    const gl = this.gl;
    gl.viewport(0, 0, this.canvas.width, this.canvas.height);
    const [cr, cg, cb, ca] = this.clearColor;
    gl.clearColor(cr, cg, cb, ca);
    gl.clear(gl.COLOR_BUFFER_BIT);
    gl.enable(gl.BLEND);
    gl.blendFunc(gl.SRC_ALPHA, gl.ONE_MINUS_SRC_ALPHA);
    const view = this.viewMatrix();

    const alphaLoc = gl.getAttribLocation(this.lineProgram, 'a_alphaScale');

    if (this.edgeVertexCount > 0) {
      gl.useProgram(this.lineProgram);
      gl.uniformMatrix3fv(gl.getUniformLocation(this.lineProgram, 'u_view'), false, view);
      gl.uniform4f(gl.getUniformLocation(this.lineProgram, 'u_color'), ...this.edgeColor);
      gl.bindBuffer(gl.ARRAY_BUFFER, this.edgeBuffer);
      const loc = gl.getAttribLocation(this.lineProgram, 'a_pos');
      gl.enableVertexAttribArray(loc);
      gl.vertexAttribPointer(loc, 2, gl.FLOAT, false, 0, 0);
      // Only the base pass reads per-vertex weight; the
      // highlight/selected passes below force a constant 1.0 instead.
      gl.bindBuffer(gl.ARRAY_BUFFER, this.edgeAlphaBuffer);
      gl.enableVertexAttribArray(alphaLoc);
      gl.vertexAttribPointer(alphaLoc, 1, gl.FLOAT, false, 0, 0);
      gl.drawArrays(gl.LINES, 0, this.edgeVertexCount);
    }

    // The hovered node's own edges, redrawn over the dim base
    // pass in highlightColor at full alpha (same program, same buffer
    // layout, just the small highlight-only vertex set and a brighter
    // color/opacity than the base edges' 0.3 alpha).
    if (this.highlightEdgeVertexCount > 0) {
      gl.useProgram(this.lineProgram);
      gl.uniformMatrix3fv(gl.getUniformLocation(this.lineProgram, 'u_view'), false, view);
      gl.uniform4f(gl.getUniformLocation(this.lineProgram, 'u_color'), this.highlightColor[0], this.highlightColor[1], this.highlightColor[2], 0.9);
      gl.bindBuffer(gl.ARRAY_BUFFER, this.highlightEdgeBuffer);
      const hloc = gl.getAttribLocation(this.lineProgram, 'a_pos');
      gl.enableVertexAttribArray(hloc);
      gl.vertexAttribPointer(hloc, 2, gl.FLOAT, false, 0, 0);
      gl.disableVertexAttribArray(alphaLoc);
      gl.vertexAttrib1f(alphaLoc, 1.0);
      gl.drawArrays(gl.LINES, 0, this.highlightEdgeVertexCount);
    }

    // The selected node's own edges, persistent
    // regardless of hover, in selectedColor so it never reads as the same
    // thing as the hover highlight above.
    if (this.selectedEdgeVertexCount > 0) {
      gl.useProgram(this.lineProgram);
      gl.uniformMatrix3fv(gl.getUniformLocation(this.lineProgram, 'u_view'), false, view);
      gl.uniform4f(gl.getUniformLocation(this.lineProgram, 'u_color'), this.selectedColor[0], this.selectedColor[1], this.selectedColor[2], 0.9);
      gl.bindBuffer(gl.ARRAY_BUFFER, this.selectedEdgeBuffer);
      const sloc = gl.getAttribLocation(this.lineProgram, 'a_pos');
      gl.enableVertexAttribArray(sloc);
      gl.vertexAttribPointer(sloc, 2, gl.FLOAT, false, 0, 0);
      gl.disableVertexAttribArray(alphaLoc);
      gl.vertexAttrib1f(alphaLoc, 1.0);
      gl.drawArrays(gl.LINES, 0, this.selectedEdgeVertexCount);
    }

    if (this.nodeCount > 0) {
      gl.useProgram(this.pointProgram);
      gl.uniformMatrix3fv(gl.getUniformLocation(this.pointProgram, 'u_view'), false, view);
      gl.uniform4f(gl.getUniformLocation(this.pointProgram, 'u_color'), ...this.nodeColor);
      gl.uniform1f(gl.getUniformLocation(this.pointProgram, 'u_pointSize'), this.pointSize());
      gl.bindBuffer(gl.ARRAY_BUFFER, this.nodeBuffer);
      const loc = gl.getAttribLocation(this.pointProgram, 'a_pos');
      gl.enableVertexAttribArray(loc);
      gl.vertexAttribPointer(loc, 2, gl.FLOAT, false, 0, 0);
      gl.drawArrays(gl.POINTS, 0, this.nodeCount);

      // Persistent selection marker, drawn BEFORE the
      // ephemeral hover marker below so a simultaneously-hovered selected
      // node still reads as "hovered" (the more immediate signal) rather
      // than the two rings competing.
      if (this.selectedIndex != null && this.selectedIndex < this.nodeCount) {
        gl.uniform4f(gl.getUniformLocation(this.pointProgram, 'u_color'), ...this.selectedColor);
        gl.uniform1f(gl.getUniformLocation(this.pointProgram, 'u_pointSize'), this.pointSize() * 1.5);
        gl.drawArrays(gl.POINTS, this.selectedIndex, 1);
      }

      // Hover highlight: one extra point over the picked node — the node
      // buffer is index-ordered, so drawArrays(first = index, count = 1)
      // addresses it with no extra buffer.
      if (this.hoveredIndex != null && this.hoveredIndex < this.nodeCount) {
        gl.uniform4f(gl.getUniformLocation(this.pointProgram, 'u_color'), ...this.highlightColor);
        gl.uniform1f(gl.getUniformLocation(this.pointProgram, 'u_pointSize'), this.pointSize() * 1.8);
        gl.drawArrays(gl.POINTS, this.hoveredIndex, 1);
      }
    }
  }

  bindInput() {
    const canvas = this.canvas;
    let dragging = false;
    let last = null;

    // A click is a pointerdown/pointerup pair with barely
    // any movement between them — anything past the threshold was a pan,
    // not a click, so onNodeClick only fires for the former.
    let downAt = null;
    const CLICK_SLOP = 4;

    canvas.addEventListener('pointerdown', (e) => {
      dragging = true;
      last = { x: e.clientX, y: e.clientY };
      downAt = last;
      canvas.setPointerCapture(e.pointerId);
    });
    canvas.addEventListener('pointermove', (e) => {
      if (!dragging) return;
      // Screen y grows downward, world y upward (see viewMatrix's positive sy).
      this.camera.x -= (e.clientX - last.x) / this.camera.zoom;
      this.camera.y += (e.clientY - last.y) / this.camera.zoom;
      last = { x: e.clientX, y: e.clientY };
    });
    canvas.addEventListener('pointerup', (e) => {
      dragging = false;
      if (this.gl && downAt && Math.hypot(e.clientX - downAt.x, e.clientY - downAt.y) <= CLICK_SLOP) {
        const picked = this.pick(e.clientX, e.clientY);
        if (picked != null) { if (this.onNodeClick) this.onNodeClick(picked); }
        // A real click that hit empty canvas — not a pan — is the
        // conventional "deselect" gesture (closes whichever inline card
        // was open).
        else if (this.onBackgroundClick) this.onBackgroundClick();
      }
      downAt = null;
    });
    canvas.addEventListener('wheel', (e) => {
      e.preventDefault();
      const factor = Math.exp(-e.deltaY * 0.0015);
      this.camera.zoom = Math.min(50, Math.max(0.02, this.camera.zoom * factor));
    }, { passive: false });

    // Hover: one pick per animation frame at most, and only while not
    // dragging (a pan is not a hover).
    let pickQueued = false;
    canvas.addEventListener('pointermove', (e) => {
      if (dragging || pickQueued) return;
      pickQueued = true;
      const { clientX, clientY } = e;
      requestAnimationFrame(() => {
        pickQueued = false;
        if (!this.gl) return;
        const picked = this.pick(clientX, clientY);
        if (picked !== this.hoveredIndex) {
          this.hoveredIndex = picked;
          this.updateHighlightEdges(picked);
          if (this.onHover) this.onHover(picked);
        }
      });
    });
    canvas.addEventListener('pointerleave', () => {
      if (this.hoveredIndex != null) {
        this.hoveredIndex = null;
        this.updateHighlightEdges(null);
        if (this.onHover) this.onHover(null);
      }
    });
  }

  // Node hit-testing via the id-buffer: render every node's index as a
  // color into the offscreen framebuffer, read the one pixel under the
  // cursor back, decode. One draw call + one readPixels per throttled
  // mousemove — cost independent of node count on the CPU side, exactly
  // why this is not a CPU loop over 100k nodes.
  pick(clientX, clientY) {
    const gl = this.gl;
    if (!gl || this.nodeCount === 0) return null;
    const rect = this.canvas.getBoundingClientRect();
    const px = Math.round((clientX - rect.left) * this.dpr);
    // readPixels' origin is bottom-left; client coordinates are top-down.
    const py = this.canvas.height - 1 - Math.round((clientY - rect.top) * this.dpr);
    if (px < 0 || py < 0 || px >= this.canvas.width || py >= this.canvas.height) return null;

    gl.bindFramebuffer(gl.FRAMEBUFFER, this.pickFramebuffer);
    gl.viewport(0, 0, this.canvas.width, this.canvas.height);
    gl.disable(gl.BLEND); // id colors must land exact, never alpha-mixed
    gl.clearColor(0, 0, 0, 0);
    gl.clear(gl.COLOR_BUFFER_BIT);

    gl.useProgram(this.pickProgram);
    gl.uniformMatrix3fv(gl.getUniformLocation(this.pickProgram, 'u_view'), false, this.viewMatrix());
    // A touch larger than the visible sprite so hovering is forgiving.
    gl.uniform1f(gl.getUniformLocation(this.pickProgram, 'u_pointSize'), this.pointSize() * 1.5);
    gl.bindBuffer(gl.ARRAY_BUFFER, this.nodeBuffer);
    const posLoc = gl.getAttribLocation(this.pickProgram, 'a_pos');
    gl.enableVertexAttribArray(posLoc);
    gl.vertexAttribPointer(posLoc, 2, gl.FLOAT, false, 0, 0);
    gl.bindBuffer(gl.ARRAY_BUFFER, this.idBuffer);
    const idLoc = gl.getAttribLocation(this.pickProgram, 'a_id');
    gl.enableVertexAttribArray(idLoc);
    gl.vertexAttribPointer(idLoc, 1, gl.FLOAT, false, 0, 0);
    gl.drawArrays(gl.POINTS, 0, this.nodeCount);

    const pixel = new Uint8Array(4);
    gl.readPixels(px, py, 1, 1, gl.RGBA, gl.UNSIGNED_BYTE, pixel);
    // Leave attribute state clean for the visible pass (a_id has no
    // meaning to the other programs' layouts).
    gl.disableVertexAttribArray(idLoc);
    gl.bindFramebuffer(gl.FRAMEBUFFER, null);

    const id = pixel[0] + pixel[1] * 256 + pixel[2] * 65536;
    return id === 0 ? null : id - 1;
  }
}
