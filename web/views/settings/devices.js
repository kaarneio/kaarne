// SPDX-License-Identifier: AGPL-3.0-or-later
// Settings → Instance → Devices: pair a phone to a
// MEMBER, list every paired device with its owner, revoke one (a device
// belongs to one member, admin sees all; 30-day
// lifetime; a typed code and a QR code).
//
// A section of the Instance tier, rendered by settings/index.js — no route of
// its own. Admin only: for anyone else this renders nothing at all (the
// section is absent, not disabled).
//
// The pairing code is a short-lived secret (single use, 5 minutes). It lives
// in this closure's memory for the few minutes it is valid and nowhere else:
// never localStorage / sessionStorage / cookies, never console.*, never the
// clipboard (the Copy button copies the ADDRESS, without the code). The one
// place it travels is the QR code: the phone's own
// camera app opens http://<PC network address>:<port>/m.html#/pair?code=<code>
// and the phone page prefills the code from that hash and removes it from the
// address bar. The typed code keeps working beside it. A QR must never encode
// a loopback address, so on a dashboard open on 127.0.0.1 the admin types the
// PC's network address first. When the countdown reaches zero the code and QR
// are dropped and the panel goes back to the picker.
//
// The QR matrix comes from the vendored web/vendor/qrcode.js (pure
// computation) and is drawn as inline SVG elements with attributes only — no
// style attribute, no eval, no data: URL — so the page's CSP is unchanged.
//
// Every device row has
// "New code" (POST /api/devices/:id/repair — the SAME row gets a new token at once,
// so the phone's old sign-in stops; the code + QR panel is the pairing panel, shown
// above the list and naming the device), and a revoked or expired row has Delete
// (DELETE /api/devices/:id, 409 for an active one). Revoked and expired rows are
// hidden unless "Show revoked" is ticked; "Delete all revoked" removes every one of
// them behind one confirmation that lists member and label of each. The server
// keeps ONE pending code: a new pairing replaces a re-pair code and vice versa, so
// this view shows one panel at a time.
//
// built from the kit: settings/subPanel.js (titledSection), ui/form.js (field), ui/list.js
// (dataTable), ui/dialog.js (confirm), ui/states.js (loading, errorNotice,
// emptyState) and dom.js (badge, copyButton, fmtAgo, fmtDateTime, notice).

import { api, friendlyMessage } from '../../api.js';
import { el, replace, notice, badge, copyButton, fmtAgo, fmtDateTime, parseServerTime } from '../../dom.js';
import { titledSection } from './subPanel.js'; // Header bar above, one titleless card below
import { field } from '../../ui/form.js';
import { dataTable } from '../../ui/list.js';
import { confirm } from '../../ui/dialog.js';
import { notify } from '../../ui/notices.js'; // UX-NOTICES
import { loading, errorNotice, emptyState } from '../../ui/states.js';
import { pref } from '../../ui/prefs.js';
import qrcode from '../../vendor/qrcode.js';
import { REMOTE_ACCESS_PATH } from './remoteAccess.js';

const SVG_NS = 'http://www.w3.org/2000/svg';
const QR_QUIET_ZONE = 4; // modules of white border the QR spec requires
const QR_PX_PER_MODULE = 6;

// "New code" is the recovery path: one click, code + QR at once. On a dashboard
// open on loopback the QR needs the PC's network address, so the last one the admin typed is kept
// (an address, not a secret — never the code) and prefills the next panel.
export const PC_ADDRESS_KEY = 'kaarne.devices.pcAddress';
const pcAddressPref = pref(PC_ADDRESS_KEY);
function storedPcAddress() { try { return pcAddressPref.get() ?? ''; } catch { return ''; } }

// m:ss for the remaining validity of a pairing code; null once it has run out.
export function fmtRemaining(expiresAt, now = Date.now()) {
  const ms = parseServerTime(expiresAt);
  if (ms == null) return null;
  const s = Math.ceil((ms - now) / 1000);
  if (s <= 0) return null;
  return `${Math.floor(s / 60)}:${String(s % 60).padStart(2, '0')}`;
}

// ---- the address the phone opens --------------------------------------------

const DOTTED_QUAD = /^(?:(?:25[0-5]|2[0-4]\d|1\d\d|[1-9]?\d)\.){3}(?:25[0-5]|2[0-4]\d|1\d\d|[1-9]?\d)$/;
const HOST_NAME = /^(?=.{1,253}$)[A-Za-z0-9](?:[A-Za-z0-9-]{0,61}[A-Za-z0-9])?(?:\.[A-Za-z0-9](?:[A-Za-z0-9-]{0,61}[A-Za-z0-9])?)*$/;
// A syntactically valid IPv6 literal (hex groups, one optional '::', optional trailing dotted quad).
function isIpv6Literal(s) {
  if (!/^[0-9A-Fa-f:.]+$/.test(s) || !s.includes(':')) return false;
  const halves = s.split('::');
  if (halves.length > 2) return false;
  let groups = 0;
  for (const half of halves) {
    if (half === '') continue;
    const parts = half.split(':');
    for (let i = 0; i < parts.length; i++) {
      const g = parts[i];
      if (i === parts.length - 1 && g.includes('.')) { if (!DOTTED_QUAD.test(g)) return false; groups += 2; continue; }
      if (!/^[0-9A-Fa-f]{1,4}$/.test(g)) return false;
      groups += 1;
    }
  }
  return halves.length === 2 ? groups <= 7 : groups === 8;
}

// True for every spelling of "this machine only": empty, localhost (and
// *.localhost), 127.0.0.0/8, 0.0.0.0/8, ::1, :: and the IPv4-mapped forms. A
// QR code or address built from one of these is useless on a phone.
export function isLoopbackHost(host) {
  const h = String(host ?? '').trim().replace(/^\[|\]$/g, '').toLowerCase();
  if (!h) return true;
  if (h === 'localhost' || h.endsWith('.localhost')) return true;
  if (h.includes(':')) {
    if (/^[0:]+$/.test(h)) return true; // :: and 0:0:0:0:0:0:0:0
    if (/^[0:]*:0*1$/.test(h)) return true; // ::1 and its long forms
    const mapped = h.match(/^(?:0*:)+ffff:(\d+\.\d+\.\d+\.\d+)$/);
    return mapped ? isLoopbackHost(mapped[1]) : false;
  }
  if (DOTTED_QUAD.test(h)) {
    const first = Number(h.split('.')[0]);
    return first === 127 || first === 0;
  }
  return false;
}

// What the admin typed → {host, port} the phone can use, or {error}. Accepts
// `192.168.1.20`, `pc.lan`, `192.168.1.20:8779`, `[fe80::1]:8779` (and tolerates
// a pasted `http://…/path`). Nothing that could change the URL's meaning (user
// info, path, query, whitespace) survives. error: 'empty' | 'loopback' | 'invalid'.
export function parseNetworkAddress(input, defaultPort = '') {
  const t = String(input ?? '').trim().replace(/^https?:\/\//i, '').replace(/[/?#].*$/, '');
  if (!t) return { error: 'empty' };
  let host = t;
  let port = String(defaultPort ?? '');
  const bracket = t.match(/^\[([^\]]*)\](?::(\d*))?$/);
  if (bracket) {
    host = bracket[1];
    if (bracket[2]) port = bracket[2];
    if (!isIpv6Literal(host)) return { error: 'invalid' };
  } else if ((t.match(/:/g) ?? []).length >= 2) {
    // A bare IPv6 literal (no brackets, so no port can be told apart from the address).
    if (!isIpv6Literal(t)) return { error: 'invalid' };
  } else {
    const colon = t.match(/^([^:]*):(\d*)$/);
    if (colon) { host = colon[1]; if (colon[2]) port = colon[2]; }
    if (host.includes(':')) return { error: 'invalid' };
    // Only a strict decimal dotted quad is an IP: 0x7f.1, 2130706433 and 0177.0.0.1
    // are other spellings of 127.0.0.1 in some URL parsers, so refuse them outright.
    if (/^[0-9.]+$/.test(host) || /^0x/i.test(host.split('.')[0])) {
      if (!DOTTED_QUAD.test(host)) return { error: 'invalid' };
    } else if (!HOST_NAME.test(host)) {
      return { error: 'invalid' };
    }
  }
  if (isLoopbackHost(host)) return { error: 'loopback' };
  if (port !== '') {
    if (!/^\d{1,5}$/.test(port) || Number(port) < 1 || Number(port) > 65535) return { error: 'invalid' };
    port = String(Number(port));
  }
  return { host: host.toLowerCase(), port };
}

function authority({ host, port }) {
  const h = host.includes(':') ? `[${host}]` : host;
  return port && port !== '80' ? `${h}:${port}` : h;
}

// The phone page's address (no code in it — this is the one that is shown and copied).
export function pairingAddress({ host, port = '' }) {
  if (isLoopbackHost(host)) throw new Error('pairingAddress: a loopback address cannot be reached from a phone');
  return `http://${authority({ host, port })}/m.html`;
}

// The text the QR code carries. Throws for a loopback/empty host or a code that
// is not plain letters and digits (the page never builds a URL it cannot vouch for).
export function pairingUrl({ host, port = '', code }) {
  const c = String(code ?? '').trim();
  if (!/^[A-Za-z0-9]{4,16}$/.test(c)) throw new Error('pairingUrl: not a pairing code');
  return `${pairingAddress({ host, port })}#/pair?code=${encodeURIComponent(c)}`;
}

// ---- the WireGuard tunnel -----------------------------------

const TUNNEL_HINT = 'the tunnel address — works on the phone with the kaarne tunnel on, or type the Wi-Fi address';

function ipv4ToInt(s) {
  if (typeof s !== 'string' || !DOTTED_QUAD.test(s)) return null;
  return s.split('.').reduce((acc, part) => acc * 256 + Number(part), 0);
}

// "10.77.0.1/24" → {ip: '10.77.0.1', bits: 24}; a bare address is a /32; null for anything that is not IPv4 CIDR.
export function parseIpv4Cidr(text) {
  const m = String(text ?? '').trim().match(/^([0-9.]+)(?:\/(\d{1,2}))?$/);
  if (!m || ipv4ToInt(m[1]) == null) return null;
  const bits = m[2] == null ? 32 : Number(m[2]);
  return bits > 32 ? null : { ip: m[1], bits };
}

// Is the IPv4 address inside the CIDR (host bits of the CIDR are ignored: '10.77.0.1/24' is the 10.77.0.0/24 network)?
// False for anything unparsable, any IPv6, and a missing side — never throws.
export function ipv4InSubnet(address, cidr) {
  const net = parseIpv4Cidr(cidr);
  const host = ipv4ToInt(String(address ?? '').trim());
  if (!net || host == null) return false;
  if (net.bits === 0) return true;
  const span = 2 ** (32 - net.bits);
  return Math.floor(host / span) === Math.floor(ipv4ToInt(net.ip) / span);
}

// GET /api/instance/remote-access → {subnet, prefill}, or null when there is nothing to use. `subnet` (record.subnet,
// else the adapter's own address with its prefix) is what the Last address badge tests; `prefill` ('<tunnel
// address>:<daemon port>') is set only while the tunnel is up. The WireGuard UDP port is NOT the daemon port.
export function tunnelFacts(report) {
  if (!report || typeof report !== 'object') return null;
  const adapterAddress = report.adapter?.address;
  const subnet = [report.record?.subnet, adapterAddress].find((s) => parseIpv4Cidr(s) && String(s).includes('/')) ?? null;
  const ip = parseIpv4Cidr(adapterAddress)?.ip;
  const port = Number(report.daemon?.port);
  const prefill = report.state === 'tunnel_up' && ip && Number.isInteger(port) && port >= 1 && port <= 65535 ? `${ip}:${port}` : null;
  return subnet || prefill ? { subnet, prefill } : null;
}

// Where this dashboard is open: the prefill for the address field. A loopback
// hostname is not offered (the admin must type the network address).
export function defaultNetworkAddress(loc = globalThis.location) {
  const hostname = String(loc?.hostname ?? '');
  const loopback = isLoopbackHost(hostname);
  return { host: loopback ? '' : hostname, port: String(loc?.port ?? ''), loopback, hostname };
}

// ---- the QR code --------------------------------------------------------------

// text → {size, rows}; rows[r][c] === true is a dark module. Error correction M,
// smallest version that fits, byte mode.
export function qrMatrix(text) {
  const qr = qrcode(0, 'M');
  qr.addData(String(text), 'Byte');
  qr.make();
  const size = qr.getModuleCount();
  const rows = [];
  for (let r = 0; r < size; r++) {
    const row = [];
    for (let c = 0; c < size; c++) row.push(qr.isDark(r, c));
    rows.push(row);
  }
  return { size, rows };
}

// Path data of the dark modules: one `M x y h w v1 h-w z` per horizontal run.
export function qrPathData(matrix, quiet = QR_QUIET_ZONE) {
  const parts = [];
  for (let r = 0; r < matrix.size; r++) {
    let c = 0;
    while (c < matrix.size) {
      if (!matrix.rows[r][c]) { c++; continue; }
      const start = c;
      while (c < matrix.size && matrix.rows[r][c]) c++;
      parts.push(`M${start + quiet} ${r + quiet}h${c - start}v1h-${c - start}z`);
    }
  }
  return parts.join('');
}

// Inline SVG, attributes only (the page's CSP forbids style attributes): a
// white square carrying the quiet zone and one black path. Always black on
// white whatever the theme — a camera needs the contrast.
export function qrSvg(matrix, { label = 'QR code to pair a phone' } = {}) {
  const n = matrix.size + 2 * QR_QUIET_ZONE;
  const svg = document.createElementNS(SVG_NS, 'svg');
  svg.setAttribute('viewBox', `0 0 ${n} ${n}`);
  svg.setAttribute('width', String(n * QR_PX_PER_MODULE));
  svg.setAttribute('height', String(n * QR_PX_PER_MODULE));
  svg.setAttribute('shape-rendering', 'crispEdges');
  svg.setAttribute('role', 'img');
  svg.setAttribute('aria-label', label);
  svg.classList.add('device-pairing-qr');
  const bg = document.createElementNS(SVG_NS, 'rect');
  bg.setAttribute('width', String(n));
  bg.setAttribute('height', String(n));
  bg.setAttribute('fill', '#ffffff');
  const dark = document.createElementNS(SVG_NS, 'path');
  dark.setAttribute('fill', '#000000');
  dark.setAttribute('d', qrPathData(matrix));
  svg.append(bg, dark);
  return svg;
}

// The ntfy topic a member's pushes go to: the scheme of PushPublisher::topic_for in
// src/kaarne/Mcp/PushPublisher.cpp -- "kaarne-" + the slug cut at 48 bytes, every byte outside [A-Za-z0-9_-] becoming
// '_'. Keep the two in step. The relay URL itself (env KAARNE_PUSH_URL) is never shown here.
const PUSH_TOPIC_SLUG_MAX = 48;
function sanitisedSlug(slug) {
  let out = '';
  for (const b of new TextEncoder().encode(String(slug ?? '')).slice(0, PUSH_TOPIC_SLUG_MAX)) {
    const plain = (b >= 0x61 && b <= 0x7a) || (b >= 0x41 && b <= 0x5a) || (b >= 0x30 && b <= 0x39) || b === 0x5f || b === 0x2d;
    out += plain ? String.fromCharCode(b) : '_';
  }
  return out;
}
export function pushTopic(slug) {
  return 'kaarne-' + sanitisedSlug(slug);
}

// The topic cell. A topic is copied into a phone app, so it is a .device-topic run that never wraps (the browser would
// break it at its hyphen).
function topicCell(slug) {
  return el('div', {}, el('span', { class: 'mono device-topic' }, pushTopic(slug)));
}

// A topic table does not squeeze its topics: when it is wider than its card, it scrolls in this box.
const topicTable = (spec) => el('div', { class: 'device-table' }, dataTable(spec));

function memberName(p) {
  return p.label && p.label !== p.slug ? `${p.label} (${p.slug})` : p.slug;
}

// renderDevices(container, ctx, {tickMs}) — tickMs is the countdown refresh
// period (default 1 s); a test passes a small value.
export async function renderDevices(container, ctx, { tickMs = 1000 } = {}) {
  const me = ctx?.state?.me;
  if (!me?.isAdmin) { replace(container); return null; }

  replace(container, loading());
  let principals;
  let devices;
  try {
    [principals, devices] = await Promise.all([api.get('/api/principals'), api.get('/api/devices')]);
  } catch (e) {
    replace(container, errorNotice(e));
    return null;
  }
  // The tunnel report is read ONCE; any failure (an older daemon answers 404) changes nothing.
  let tunnel = null;
  try { tunnel = tunnelFacts(await api.get(REMOTE_ACCESS_PATH)); } catch { tunnel = null; }

  const members = principals.filter((p) => !p.revokedAt);
  const message = el('div', {});
  const pairMessage = el('div', {});
  let pairing = null; // { code, expiresAt, principal, device: null | {id, label} } — memory only
  let showInactive = false; // Revoked and expired rows are hidden unless asked for
  let timer = null;

  // ---- Pair a phone --------------------------------------------------------

  const memberSelect = el('select', { 'aria-label': 'Member' },
    members.map((p) => el('option', { value: p.slug }, memberName(p) + (p.slug === me.slug ? ' — you' : ''))));
  memberSelect.value = members.some((p) => p.slug === me.slug) ? me.slug : (members[0]?.slug ?? '');
  const pairBtn = el('button', { class: 'btn btn-primary', type: 'button' }, 'Pair a phone');
  const pairHost = el('div', {});
  const repairHost = el('div', { class: 'device-repair-host' }); // A re-pair code shows above the list it belongs to

  function stopTimer() { if (timer != null) { clearInterval(timer); timer = null; } }

  // The panel is built once per pairing (so the address field keeps focus and
  // its text while the countdown ticks); a tick only rewrites the remaining time.
  let remainingNode = null;

  function addressHint(error, typed, defaults) {
    if (error === 'loopback' || (error === 'empty' && defaults.loopback)) {
      const what = typed || defaults.hostname || 'a loopback address';
      return `${what} is this PC only — the phone cannot reach it. Type this PC's network address (for example 192.168.1.20) to get the QR code.`;
    }
    if (error === 'invalid') {
      return 'That is not a usable address. Use the PC\'s IP address (for example 192.168.1.20) or its host name, optionally followed by :port.';
    }
    return 'Type this PC\'s network address (for example 192.168.1.20) to get the QR code.';
  }

  function buildPairingPanel(p) {
    const owner = members.find((m) => m.slug === p.principal) ?? { slug: p.principal, label: p.principal };
    const defaults = defaultNetworkAddress();
    const addressInput = el('input', {
      type: 'text', class: 'mono', name: 'pc-address', autocomplete: 'off', spellcheck: 'false',
      placeholder: '192.168.1.20', 'aria-label': 'PC network address',
      // the dashboard host, else what the admin typed last, else (tunnel up, nothing typed) the tunnel address:daemon port
      value: defaults.host || storedPcAddress() || tunnel?.prefill || '',
    });
    const hint = el('p', { class: 'field-help device-pairing-hint', 'aria-live': 'polite' });
    const qrHost = el('div', { class: 'device-pairing-qr-host' });
    const addressHost = el('p', {});
    remainingNode = el('strong', { class: 'device-pairing-remaining' }, fmtRemaining(p.expiresAt) ?? '');

    function drawAddress(typed = false) {
      const parsed = parseNetworkAddress(addressInput.value, defaults.port);
      if (parsed.error) {
        replace(qrHost);
        replace(addressHost);
        replace(hint, addressHint(parsed.error, addressInput.value.trim(), defaults));
        return;
      }
      // an address inside the tunnel subnet is named for what it is; any other valid address needs no hint
      replace(hint, tunnel?.subnet && ipv4InSubnet(parsed.host, tunnel.subnet) ? TUNNEL_HINT : null);
      // The next panel's QR shows at once — only what the admin TYPED is kept (never the tunnel prefill)
      if (typed === true && defaults.loopback) pcAddressPref.set(addressInput.value.trim());
      replace(qrHost, qrSvg(qrMatrix(pairingUrl({ ...parsed, code: p.code }))));
      const address = pairingAddress(parsed);
      replace(addressHost, 'Or open on the phone: ', el('span', { class: 'mono device-pairing-address' }, address), ' ',
        copyButton(address, 'Copy address'));
    }
    addressInput.addEventListener('input', () => drawAddress(true));
    drawAddress();

    return el('div', { class: 'device-pairing' },
      field('PC network address', addressInput, {
        help: 'The phone opens this address, so it must be one the phone can reach (same Wi-Fi). Not 127.0.0.1 or localhost.',
      }),
      hint,
      qrHost,
      el('p', { class: 'field-help' }, 'Scan the QR code with the phone\'s camera, or open the address and type this code:'),
      // Large type via the existing .stat-value class: the page's CSP forbids
      // inline style attributes and style.css is not this task's to edit.
      el('div', { class: 'stat-value mono device-pairing-code', 'aria-label': 'Pairing code' }, p.code),
      p.device
        ? el('p', { class: 'device-repair-for' }, 'New code for ', el('strong', {}, p.device.label), ', paired as ', el('strong', {}, memberName(owner)),
          '. Its old sign-in stopped working. Valid for ', remainingNode, ' (single use).')
        : el('p', {}, 'For ', el('strong', {}, memberName(owner)), ' — valid for ', remainingNode, ' (single use).'),
      addressHost);
  }

  function clearPanels() { replace(pairHost); replace(repairHost); }

  function drawPairing() {
    if (!pairing) { remainingNode = null; clearPanels(); return; }
    const remaining = fmtRemaining(pairing.expiresAt);
    if (remaining == null) { pairing = null; remainingNode = null; stopTimer(); clearPanels(); return; }
    const host = pairing.device ? repairHost : pairHost;
    if (remainingNode?.isConnected && host.firstChild) { remainingNode.textContent = remaining; return; }
    clearPanels(); // one pending code on the server, so one panel on the page
    replace(host, buildPairingPanel(pairing));
  }

  // A code from /pairings or from /:id/repair: a fresh panel (new code, new QR) and the countdown.
  function showCode(next) {
    pairing = next;
    remainingNode = null;
    clearPanels();
    stopTimer();
    timer = setInterval(() => {
      if (!pairHost.isConnected) { stopTimer(); return; }
      drawPairing();
    }, tickMs);
    timer.unref?.(); // Node (tests) only; a browser's numeric id has no unref
    drawPairing();
  }

  pairBtn.addEventListener('click', async () => {
    const slug = memberSelect.value;
    if (!slug) return;
    replace(pairMessage);
    pairBtn.disabled = true;
    try {
      const res = await api.post('/api/devices/pairings', { principal: slug });
      showCode({ code: res.code, expiresAt: res.expiresAt, principal: res.principal ?? slug, device: null });
      notify('Pairing code created.', { variant: 'success', id: 'device-pair' }); // UX-NOTICES
    } catch (e) {
      replace(pairMessage, notice('critical', friendlyMessage(e)));
    } finally {
      pairBtn.disabled = false;
    }
  });

  const pairCard = titledSection({
    key: 'devices-pair', title: 'Pair a phone',
    body: el('div', {},
      el('p', { class: 'field-help' },
        'The phone acts as the member you pick: it sees only that member\'s workspaces, and replies to questions as them. ' +
        'The code is single use and expires in a few minutes; the paired device stays signed in for 30 days. ' +
        'Away from home, a phone with the kaarne WireGuard tunnel switched on reaches this PC over the tunnel address.'),
      members.length
        ? el('div', { class: 'form-row' }, field('Member', memberSelect), pairBtn)
        : emptyState({ text: 'There are no active members to pair a phone for.' }),
      pairMessage,
      pairHost),
  });

  // ---- Devices list ---------------------------------------------------------

  const listHost = el('div', {});

  function deviceOwner(d) {
    const p = d.principal ?? {};
    return el('span', {}, p.label ?? p.slug ?? '—', ' ', el('span', { class: 'mono muted' }, p.slug ? `(${p.slug})` : ''));
  }

  async function revoke(d) {
    const who = d.principal?.label ?? d.principal?.slug ?? 'this member';
    const ok = await confirm({
      title: 'Revoke this device?',
      body: `"${d.label}" is paired as ${who}. It stops working immediately and ${who} must pair it again to use it.`,
      confirmLabel: 'Revoke device',
      danger: true,
    });
    if (!ok) return;
    try {
      await api.post(`/api/devices/${encodeURIComponent(d.deviceId)}/revoke`);
      notify(`Device "${d.label}" revoked.`, { variant: 'success', id: 'device-revoke' }); // UX-NOTICES
      await loadList();
    } catch (e) {
      replace(message, notice('critical', friendlyMessage(e)));
    }
  }

  const ownerName = (d) => d.principal?.label ?? d.principal?.slug ?? 'this member';
  const isExpired = (d) => parseServerTime(d.expiresAt) != null && parseServerTime(d.expiresAt) <= Date.now();
  const isInactive = (d) => Boolean(d.revokedAt) || isExpired(d); // what Delete accepts (the server: 409 otherwise)

  // A new code for the SAME device row, ONE click (the recovery path; no dialog): the server
  // rotates the token at once — the phone's old sign-in stops, the panel says so — and the code + QR show
  // above the list straight away.
  async function repair(d) {
    replace(message);
    try {
      const res = await api.post(`/api/devices/${encodeURIComponent(d.deviceId)}/repair`);
      showCode({
        code: res.code, expiresAt: res.expiresAt, principal: res.principal ?? d.principal?.slug,
        device: { id: res.deviceId ?? d.deviceId, label: res.label ?? d.label },
      });
      notify(`New pairing code for "${d.label}".`, { variant: 'success', id: 'device-pair' }); // UX-NOTICES
      await loadList();
    } catch (e) {
      replace(message, notice('critical', friendlyMessage(e)));
    }
  }

  // Remove a revoked or expired pairing for good.
  async function remove(d) {
    const who = ownerName(d);
    const ok = await confirm({
      title: 'Delete this pairing?',
      body: `"${d.label}" (${who}) is removed from the list for good. To use that phone again, pair it as a new device.`,
      confirmLabel: 'Delete pairing',
      danger: true,
    });
    if (!ok) return;
    replace(message);
    try {
      await api.del(`/api/devices/${encodeURIComponent(d.deviceId)}`);
      notify(`Pairing "${d.label}" deleted.`, { variant: 'success', id: 'device-delete' }); // UX-NOTICES
    } catch (e) {
      replace(message, notice('critical', friendlyMessage(e)));
    }
    await loadList();
  }

  async function removeAllInactive() {
    const gone = devices.filter(isInactive);
    if (!gone.length) return;
    const ok = await confirm({
      title: `Delete ${gone.length} revoked pairing${gone.length === 1 ? '' : 's'}?`,
      // confirm() wraps the body in one <p>: plain text, one entry per pairing (member and label)
      body: `Removed from the list for good: ${gone.map((d) => `"${d.label}" (${ownerName(d)})`).join(', ')}.`,
      confirmLabel: 'Delete all',
      danger: true,
    });
    if (!ok) return;
    replace(message);
    const failed = [];
    for (const d of gone) {
      try { await api.del(`/api/devices/${encodeURIComponent(d.deviceId)}`); } catch (e) { failed.push(`"${d.label}": ${friendlyMessage(e)}`); }
    }
    if (failed.length) replace(message, notice('critical', `Not deleted: ${failed.join('; ')}`));
    if (failed.length < gone.length) notify(`${gone.length - failed.length} pairing${gone.length - failed.length === 1 ? '' : 's'} deleted.`, { variant: 'success', id: 'device-delete' }); // UX-NOTICES
    await loadList();
  }

  function statusOrAction(d) {
    const newCode = el('button', {
      class: 'btn btn-small', type: 'button', 'aria-label': `New code for ${d.label}`,
      onclick: () => repair(d),
    }, 'New code');
    if (isInactive(d)) {
      return el('span', { class: 'actions' },
        d.revokedAt ? badge('critical', 'revoked') : badge('warning', 'expired'),
        newCode,
        el('button', {
          class: 'btn btn-small btn-danger', type: 'button', 'aria-label': `Delete ${d.label}`,
          onclick: () => remove(d),
        }, 'Delete'));
    }
    return el('span', { class: 'actions' },
      newCode,
      el('button', {
        class: 'btn btn-small btn-danger', type: 'button', 'aria-label': `Revoke ${d.label}`,
        onclick: () => revoke(d),
      }, 'Revoke'));
  }

  const showInactiveCheck = el('input', {
    type: 'checkbox', 'aria-label': 'Show revoked and expired devices',
    onchange: (ev) => { showInactive = Boolean(ev.target.checked); drawList(); },
  });
  const listTools = el('div', { class: 'device-list-tools' });

  function drawTools() {
    const inactive = devices.filter(isInactive).length;
    replace(listTools,
      el('label', { class: 'check device-revoked-toggle' }, showInactiveCheck, `Show revoked (${inactive})`),
      showInactive && inactive
        ? el('button', { class: 'btn btn-small btn-danger', type: 'button', onclick: () => removeAllInactive() }, 'Delete all revoked')
        : null);
  }

  // The address the daemon last saw, plus a 'tunnel' badge when it lies inside the WireGuard subnet.
  function lastAddress(d) {
    if (!d.lastRemoteAddr) return '—';
    const address = el('span', { class: 'mono' }, d.lastRemoteAddr);
    return tunnel?.subnet && ipv4InSubnet(d.lastRemoteAddr, tunnel.subnet)
      ? el('span', {}, address, ' ', badge('info', 'tunnel'))
      : address;
  }

  function drawList() {
    drawTools();
    const rows = showInactive ? devices : devices.filter((d) => !isInactive(d));
    const hidden = devices.length - rows.length;
    replace(listHost, topicTable({
      rows,
      emptyText: hidden ? `No active device. ${hidden} revoked or expired — tick Show revoked to see them.` : 'No phone is paired yet.',
      columns: [
        { label: 'Device', render: (d) => d.label },
        { label: 'Member', render: deviceOwner },
        { label: 'Push topic', render: (d) => (d.principal?.slug ? topicCell(d.principal.slug) : '—') },
        { label: 'Paired by', render: (d) => el('span', { class: 'mono' }, d.pairedBy ?? '—') },
        { label: 'Created', render: (d) => fmtDateTime(d.createdAt) },
        { label: 'Expires', render: (d) => fmtDateTime(d.expiresAt) },
        { label: 'Last used', render: (d) => (d.lastUsedAt ? fmtAgo(d.lastUsedAt) : 'never') },
        { label: 'Last address', render: lastAddress },
        { label: '', render: statusOrAction },
      ],
    }));
  }

  async function loadList() {
    try {
      devices = (await api.get('/api/devices')).devices ?? [];
      drawList();
    } catch (e) {
      replace(message, notice('critical', friendlyMessage(e)));
    }
  }

  devices = devices.devices ?? [];
  drawList();

  // Every active member's push topic: what to subscribe to in the
  // ntfy app. A member with no paired device still has one.
  const topicsCard = titledSection({
    key: 'devices-push-topics', title: 'Push topics',
    body: el('div', {},
      el('p', { class: 'field-help' },
        'When the push relay is switched on (the KAARNE_PUSH_URL environment variable on the PC), a "something needs you" push ' +
        'for a member goes to that member\'s topic, and so does a push when someone @mentions that member in a channel or a thread. ' +
        'Subscribe the phone to its member\'s topic in the ntfy app.'),
      members.length
        ? topicTable({
          rows: members,
          emptyText: '',
          columns: [
            { label: 'Member', render: memberName },
            { label: 'Topic', render: (p) => topicCell(p.slug) },
          ],
        })
        : emptyState({ text: 'There are no active members.' })),
  });

  replace(container,
    pairCard,
    titledSection({ key: 'devices-paired', title: 'Paired devices', body: el('div', { class: 'device-list' }, listTools, repairHost, listHost, message) }),
    topicsCard);
  return { devices };
}
