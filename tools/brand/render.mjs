// SPDX-License-Identifier: AGPL-3.0-or-later
// tools/brand/render.mjs - derives every brand raster from the SVG sources.
//
//   node tools/brand/render.mjs                 regenerate desktop/src-tauri/icons/* from web/assets/brand/kaarne-mark.svg
//   node tools/brand/render.mjs --check         verify the SVG colours against web/style.css tokens, write nothing
//   node tools/brand/render.mjs --proof <dir>   also write the 16/32/256 px light+dark proofs and sizes-manifest.tsv into <dir>
//
// No npm packages, no network: it drives a local headless Microsoft Edge over the DevTools protocol (the same
// approach as the site tools) to rasterise the SVG with a transparent background, and packs the ICO itself
// (PNG-compressed entries). The SVG files are the source; nothing here is a hand-drawn raster.
// Edge path: env KAARNE_BROWSER, else the default install location.
import { spawn } from 'node:child_process';
import { createHash } from 'node:crypto';
import { mkdtempSync, rmSync, writeFileSync, readFileSync, mkdirSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join, resolve, dirname } from 'node:path';
import { fileURLToPath } from 'node:url';

const here = dirname(fileURLToPath(import.meta.url));
const root = resolve(here, '..', '..');
const brand = join(root, 'web', 'assets', 'brand');
const iconsDir = join(root, 'desktop', 'src-tauri', 'icons');
const EDGE = process.env.KAARNE_BROWSER || 'C:/Program Files (x86)/Microsoft/Edge/Application/msedge.exe';
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
const args = process.argv.slice(2);
const checkOnly = args.includes('--check');
const proofDir = args.includes('--proof') ? resolve(args[args.indexOf('--proof') + 1]) : null;

// ---- 1. colour tokens: the SVGs must use web/style.css values, nothing invented ----
function tokens() {
  const css = readFileSync(join(root, 'web', 'style.css'), 'utf8');
  const light = css.slice(css.indexOf(':root {'), css.indexOf('@media (prefers-color-scheme: dark)'));
  const darkAt = css.indexOf('@media (prefers-color-scheme: dark)');
  const dark = css.slice(darkAt, css.indexOf('}', darkAt));
  const pick = (blk, name) => (blk.match(new RegExp('--' + name + ':\\s*(#[0-9a-fA-F]{6})')) || [])[1]?.toLowerCase();
  return { light: { accent: pick(light, 'accent'), page: pick(light, 'page'), ink: pick(light, 'text-primary') },
           dark: { accent: pick(dark, 'accent'), page: pick(dark, 'page'), ink: pick(dark, 'text-primary') } };
}
function checkColours() {
  const t = tokens();
  const hexes = (f) => new Set((readFileSync(join(brand, f), 'utf8').match(/#[0-9a-fA-F]{6}/g) || []).map((h) => h.toLowerCase()));
  const want = {
    'kaarne-mark.svg': [t.light.accent, t.light.page],
    'kaarne-mark-dark.svg': [t.dark.accent, t.dark.page],
    'kaarne-wordmark.svg': [t.light.accent, t.light.page, t.light.ink],
    'kaarne-wordmark-dark.svg': [t.dark.accent, t.dark.page, t.dark.ink],
    '../../favicon.svg': [t.light.accent, t.light.page, t.dark.accent, t.dark.page],
  };
  let bad = 0;
  for (const [f, w] of Object.entries(want)) {
    const got = hexes(f), exp = new Set(w);
    const ok = got.size === exp.size && [...got].every((h) => exp.has(h));
    console.log(`${ok ? 'ok  ' : 'FAIL'} ${f}: svg {${[...got]}} vs tokens {${[...exp]}}`);
    if (!ok) bad++;
  }
  if (bad) throw new Error(`${bad} SVG(s) use colours that are not web/style.css tokens`);
}

// ---- 2. rasteriser: headless Edge over CDP ----
async function launch() {
  const profile = mkdtempSync(join(tmpdir(), 'kaarne-brand-'));
  const port = 9800 + Math.floor(Math.random() * 400);
  const proc = spawn(EDGE, ['--headless=new', `--remote-debugging-port=${port}`, `--user-data-dir=${profile}`, '--no-first-run', '--no-default-browser-check', '--disable-gpu', '--hide-scrollbars', '--disable-extensions', 'about:blank'], { stdio: 'ignore' });
  let ver = null;
  for (let i = 0; i < 80 && !ver; i++) { await sleep(250); try { ver = await (await fetch(`http://127.0.0.1:${port}/json/version`)).json(); } catch { /* not up yet */ } }
  if (!ver) { proc.kill(); throw new Error('Edge did not answer on the DevTools port: ' + EDGE); }
  const info = await (await fetch(`http://127.0.0.1:${port}/json/new?about:blank`, { method: 'PUT' })).json();
  const ws = new WebSocket(info.webSocketDebuggerUrl);
  await new Promise((res, rej) => { ws.addEventListener('open', res); ws.addEventListener('error', rej); });
  let id = 0; const pending = new Map(); const waiters = [];
  ws.addEventListener('message', (ev) => { const m = JSON.parse(ev.data); if (m.id && pending.has(m.id)) { const { res, rej } = pending.get(m.id); pending.delete(m.id); m.error ? rej(new Error(m.error.message)) : res(m.result); } else if (m.method) waiters.slice().forEach((w) => w(m.method)); });
  const send = (method, params = {}) => new Promise((res, rej) => { const i = ++id; pending.set(i, { res, rej }); ws.send(JSON.stringify({ id: i, method, params })); });
  const loaded = () => new Promise((res) => { const w = (m) => { if (m === 'Page.loadEventFired') { waiters.splice(waiters.indexOf(w), 1); res(); } }; waiters.push(w); });
  await send('Page.enable');
  let chain = Promise.resolve();
  // Rasterise a page of HTML to a transparent PNG of w x h CSS px (deviceScaleFactor 1 = exactly w x h pixels).
  // One page, one viewport: calls are serialised through `chain`, because concurrent calls once let the last viewport win.
  const shotNow = async (html, w, h, scheme) => {
      await send('Emulation.setDeviceMetricsOverride', { width: w, height: h, deviceScaleFactor: 1, mobile: false });
      await send('Emulation.setEmulatedMedia', { features: [{ name: 'prefers-color-scheme', value: scheme }] });
      await send('Emulation.setDefaultBackgroundColorOverride', { color: { r: 0, g: 0, b: 0, a: 0 } });
      const done = loaded();
      await send('Page.navigate', { url: 'data:text/html;base64,' + Buffer.from(html).toString('base64') });
      await done; await sleep(150);
      const r = await send('Page.captureScreenshot', { format: 'png', fromSurface: true, captureBeyondViewport: false });
      const png = Buffer.from(r.data, 'base64');
      if (png.readUInt32BE(16) !== w || png.readUInt32BE(20) !== h) throw new Error(`screenshot is ${png.readUInt32BE(16)}x${png.readUInt32BE(20)}, wanted ${w}x${h}`);
      return png;
  };
  return {
    shot(html, w, h, scheme = 'light') { const run = chain.then(() => shotNow(html, w, h, scheme)); chain = run.catch(() => {}); return run; },
    async close() { try { ws.close(); } catch { /* closed */ } proc.kill(); await sleep(600); try { rmSync(profile, { recursive: true, force: true }); } catch { /* best effort */ } },
  };
}

const svgUri = (f) => 'data:image/svg+xml;base64,' + readFileSync(f).toString('base64');
const iconHtml = (svgFile, px) => `<!doctype html><meta charset=utf-8><style>html,body{margin:0;background:transparent}img{display:block;width:${px}px;height:${px}px}</style><img src="${svgUri(svgFile)}">`;

// ---- 3. ICO packer (PNG-compressed entries; 256 is stored as 0 in the directory) ----
function packIco(entries /* [{px, png}] */) {
  const head = Buffer.alloc(6); head.writeUInt16LE(1, 2); head.writeUInt16LE(entries.length, 4);
  const dir = Buffer.alloc(16 * entries.length);
  let off = 6 + dir.length;
  entries.forEach((e, i) => {
    const o = i * 16;
    dir[o] = e.px >= 256 ? 0 : e.px; dir[o + 1] = e.px >= 256 ? 0 : e.px;
    dir.writeUInt16LE(1, o + 4); dir.writeUInt16LE(32, o + 6);
    dir.writeUInt32LE(e.png.length, o + 8); dir.writeUInt32LE(off, o + 12);
    off += e.png.length;
  });
  return Buffer.concat([head, dir, ...entries.map((e) => e.png)]);
}

const sha = (b) => createHash('sha256').update(b).digest('hex').slice(0, 16);
function pngSize(b) { return [b.readUInt32BE(16), b.readUInt32BE(20)]; }

// ---- 4. output assertions: every PNG is the size its name/directory entry says it is ----
const PNG_SIZES = { 'icon.png': 512, '32x32.png': 32, '128x128.png': 128, '128x128@2x.png': 256, 'StoreLogo.png': 50 };
for (const sz of [30, 44, 71, 89, 107, 142, 150, 284, 310]) PNG_SIZES[`Square${sz}x${sz}Logo.png`] = sz;
const ICO_SIZES = [16, 24, 32, 48, 64, 128, 256];
function icoEntries(ico) { // [{px, png}] as declared by the directory
  const n = ico.readUInt16LE(4), out = [];
  for (let i = 0; i < n; i++) { const o = 6 + i * 16; out.push({ px: ico[o] || 256, h: ico[o + 1] || 256, png: ico.subarray(ico.readUInt32LE(o + 12), ico.readUInt32LE(o + 12) + ico.readUInt32LE(o + 8)) }); }
  return out;
}
function verifyOutputs(dir) {
  let bad = 0, n = 0;
  const want = (what, got, exp) => { n++; if (got[0] !== exp || got[1] !== exp) { bad++; console.log(`FAIL ${what}: ${got[0]}x${got[1]}, expected ${exp}x${exp}`); } };
  for (const [name, px] of Object.entries(PNG_SIZES)) want(name, pngSize(readFileSync(join(dir, name))), px);
  const ents = icoEntries(readFileSync(join(dir, 'icon.ico')));
  if (ents.map((e) => e.px).join() !== ICO_SIZES.join()) { bad++; console.log('FAIL icon.ico directory sizes: ' + ents.map((e) => e.px)); }
  for (const e of ents) { if (e.png.subarray(1, 4).toString() !== 'PNG') { bad++; console.log(`FAIL icon.ico ${e.px}: payload is not a PNG`); continue; } want(`icon.ico entry ${e.px}`, pngSize(e.png), e.px); }
  if (bad) throw new Error(`${bad} icon output(s) do not match their declared size`);
  console.log(`ok   ${n} icon outputs match their declared pixel sizes (${Object.keys(PNG_SIZES).length} PNGs + ${ents.length} icon.ico entries)`);
}

checkColours();
if (checkOnly) { verifyOutputs(iconsDir); process.exit(0); }

const mark = join(brand, 'kaarne-mark.svg');
const markDark = join(brand, 'kaarne-mark-dark.svg');
const favicon = join(root, 'web', 'favicon.svg');
const browser = await launch();
try {
  mkdirSync(iconsDir, { recursive: true });
  const cache = new Map();
  const raster = async (px) => { if (!cache.has(px)) cache.set(px, await browser.shot(iconHtml(mark, px), px, px)); return cache.get(px); };
  const manifest = [];
  const out = (name, buf) => { writeFileSync(join(iconsDir, name), buf); manifest.push([`desktop/src-tauri/icons/${name}`, buf.length, sha(buf)]); };

  // Tauri 2 / Windows set (what `cargo tauri icon` emits for Windows; the tauri CLI is not installed here).
  for (const [name, px] of Object.entries(PNG_SIZES)) out(name, await raster(px));
  const icoSizes = ICO_SIZES;
  const icoEnts = []; for (const px of icoSizes) icoEnts.push({ px, png: await raster(px) }); // sequential, never Promise.all
  out('icon.ico', packIco(icoEnts));
  verifyOutputs(iconsDir);
  console.log(`wrote ${manifest.length} files to ${iconsDir}`);

  if (proofDir) {
    mkdirSync(proofDir, { recursive: true });
    const lines = ['file\tpx\tbytes\tsha256_16'];
    for (const m of manifest) { const f = readFileSync(join(root, m[0])); const px = m[0].endsWith('.ico') ? icoEntries(f).map((e) => pngSize(e.png).join('x')).join('+') : pngSize(f).join('x'); lines.push(`${m[0]}\t${px}\t${m[1]}\t${m[2]}`); }
    for (const [label, file] of [['favicon', favicon], ['mark-light', mark], ['mark-dark', markDark]]) {
      for (const scheme of ['light', 'dark']) {
        const sheet = (px) => `<!doctype html><meta charset=utf-8><style>html,body{margin:0}body{background:${scheme === 'dark' ? '#0d0d0d' : '#f9f9f7'};padding:16px;display:flex;gap:24px;align-items:flex-end}img{display:block}</style>` +
          [16, 32, 256].map((p) => `<img width=${p} height=${p} src="${svgUri(file)}">`).join('');
        const shot = await browser.shot(sheet(), 16 + 16 + 32 + 256 + 24 * 2 + 16, 256 + 32, scheme);
        const name = `${label}-${scheme}-16-32-256.png`;
        writeFileSync(join(proofDir, name), shot); lines.push(`${name}\t16/32/256 (${label}, prefers-color-scheme ${scheme})\t${shot.length}\t${sha(shot)}`);
      }
    }
    // The wordmark lock-ups (live <text> in the SVG source) at 1x and 2x, each on its own ground.
    for (const [file, scheme] of [['kaarne-wordmark.svg', 'light'], ['kaarne-wordmark-dark.svg', 'dark']]) {
      const html = `<!doctype html><meta charset=utf-8><style>html,body{margin:0}body{background:${scheme === 'dark' ? '#0d0d0d' : '#f9f9f7'};padding:16px;display:flex;flex-direction:column;gap:16px}img{display:block}</style>` +
        `<img width=268 height=64 src="${svgUri(join(brand, file))}"><img width=536 height=128 src="${svgUri(join(brand, file))}">`;
      const shot = await browser.shot(html, 536 + 32, 64 + 128 + 48, scheme);
      const name = `wordmark-${scheme}.png`;
      writeFileSync(join(proofDir, name), shot); lines.push(`${name}	268x64 and 536x128 (${file})	${shot.length}	${sha(shot)}`);
    }
    // The generated desktop icon files themselves: the 16/32/256 entries are read back out of icon.ico (true pixels, no scaling).
    const ents = icoEntries(readFileSync(join(iconsDir, 'icon.ico')));
    for (const scheme of ['light', 'dark']) {
      // Real pixels: NO width/height attributes, so each <img> is the entry's own PNG at 1 CSS px = 1 device px.
      const html = `<!doctype html><meta charset=utf-8><style>html,body{margin:0}body{background:${scheme === 'dark' ? '#0d0d0d' : '#f9f9f7'};padding:16px;display:flex;gap:24px;align-items:flex-end}img{display:block}</style>` +
        ents.map((e) => `<img src="data:image/png;base64,${e.png.toString('base64')}">`).join('');
      const width = 32 + ents.reduce((a, e) => a + e.px, 0) + 24 * (ents.length - 1);
      const shot = await browser.shot(html, width, 256 + 32, scheme);
      const name = `desktop-icon-ico-${scheme}-real-px-${ents.map((e) => e.px).join('-')}.png`;
      writeFileSync(join(proofDir, name), shot); lines.push(`${name}	real pixels, no scaling: icon.ico entries ${ents.map((e) => e.px)} on ${scheme} ground	${shot.length}	${sha(shot)}`);
    }
    writeFileSync(join(proofDir, 'sizes-manifest.tsv'), lines.join('\n') + '\n');
    console.log('proofs + sizes-manifest.tsv ->', proofDir);
  }
} finally { await browser.close(); }
