// SPDX-License-Identifier: AGPL-3.0-or-later
// Settings → Instance → Members, workspaces & devices → "Remote access":
// the card that says where the WireGuard path to this PC stands (states A–D below).
// It reads ONE route, GET /api/instance/remote-access (admin + loopback only; the report's
// `state` is one of not_installed | installed_no_tunnel | tunnel_down | tunnel_up), and every other field of the
// report is optional here: a missing one is simply not drawn.
//
//   A  not_installed        the install LINK to wireguard.com/install and the sentence "Kaarne downloads and installs
//                           nothing"; the wizard button is disabled. There is no download or install action anywhere.
//   B  installed_no_tunnel  what was found + "Set up remote access…" (opens the wizard).
//   C  tunnel_down          "start it in the WireGuard app" + Re-render configs… / Remove remote access… (hooks).
//   D  tunnel_up            the phones table: label, tunnel address, short public key, "seen over the tunnel" and the
//                           paired device, read from the report's peers[] (seenOverTunnel / deviceLabel); the device rows of
//                           GET /api/devices (lastRemoteAddr / lastUsedAt) are the fallback for a report without peers.
//
// There is NO elevated `wg show` button. The true handshake age needs an Administrator shell on
// Windows, so the card shows "seen over the tunnel" from the report (Kaarne's own device rows, matched by the daemon) and prints the `wg show` command for
// the user to run elevated themselves. Nothing here runs a process or touches the keys: the report carries public
// data only (the public keys), and no private key is ever read or drawn.
//
// Admin only: for anyone else this renders nothing at all (the section is absent, not disabled), like devices.js.
// Built from the kit (ui/card.js, ui/list.js, ui/states.js) and existing classes only.

import { api } from '../../api.js';
import { el, replace, notice, badge, copyButton, fmtAgo, parseServerTime } from '../../dom.js';
import { titledSection } from './subPanel.js'; // Header bar above, one titleless card below
import { dataTable } from '../../ui/list.js';
import { loading, errorNotice } from '../../ui/states.js';

export const REMOTE_ACCESS_PATH = '/api/instance/remote-access';
export const WIREGUARD_INSTALL_URL = 'https://www.wireguard.com/install/';
export const REMOTE_ACCESS_STATES = ['not_installed', 'installed_no_tunnel', 'tunnel_down', 'tunnel_up'];

// state → what the badge and the panel summary say
export const STATE_LABELS = {
  not_installed: 'not installed',
  installed_no_tunnel: 'ready to set up',
  tunnel_down: 'tunnel down',
  tunnel_up: 'tunnel up',
};
const STATE_TONES = { not_installed: 'neutral', installed_no_tunnel: 'info', tunnel_down: 'warning', tunnel_up: 'good' };

/** "remote access: tunnel up" — the tail of the panel's summary line (settings/index.js). */
export function remoteAccessSummary(state) {
  return `remote access: ${STATE_LABELS[state] ?? 'unknown'}`;
}

// "hJ2vK8mQ…AkAk=" → "hJ2v…9Qk=": the first four and the last four characters of the key (the '=' counted).
export function shortKey(key) {
  const k = String(key ?? '');
  return k.length > 12 ? `${k.slice(0, 4)}…${k.slice(-4)}` : k;
}

const hostOf = (address) => String(address ?? '').replace(/\/\d+$/, '');

// The service name a `net start` needs: the report's own name when it already carries the prefix.
function serviceNameOf(tunnel, fallbackName) {
  const name = String(tunnel?.name ?? fallbackName ?? 'kaarne');
  return name.startsWith('WireGuardTunnel$') ? name : `WireGuardTunnel$${name}`;
}

// "expires in 27 d" / "expires in 5 h" / "expired" / "revoked" for a device row.
export function expiryText(device, now = Date.now()) {
  if (device.revokedAt) return 'revoked';
  const ms = parseServerTime(device.expiresAt);
  if (ms == null) return '';
  const left = ms - now;
  if (left <= 0) return 'expired';
  const hours = left / 3600000;
  return hours >= 48 ? `expires in ${Math.floor(hours / 24)} d` : `expires in ${Math.max(1, Math.floor(hours))} h`;
}

// The newest-used active device whose last request came from this tunnel address, else null.
// lastRemoteAddr is the address the daemon saw: a phone over the tunnel appears as its 10.77.0.x.
export function deviceForPeer(peer, devices) {
  const address = hostOf(peer?.address);
  if (!address) return null;
  const hits = (devices ?? []).filter((d) => d.lastRemoteAddr === address && !d.revokedAt);
  if (!hits.length) return null;
  const used = (d) => parseServerTime(d.lastUsedAt) ?? 0;
  return hits.reduce((best, d) => (used(d) > used(best) ? d : best));
}

// ---- the report is the single source of "seen over the tunnel" ------------------------------------
// GET /api/instance/remote-access carries peers[{label, address, seenOverTunnel: null | "YYYY-MM-DD HH:MM:SS", deviceLabel?}],
// peersSeen, wgShowCommand and daemon.{reachableOverTunnel, note} (src/kaarne/RemoteAccess/Status.cpp, to_json). The daemon
// has already matched each peer's address against the device rows, so the UI reads the report; the device-row path
// (deviceForPeer) is the fallback only for a report with no peers array (an older daemon).

// The report's seenOverTunnel is SQLite's bare UTC form ("YYYY-MM-DD HH:MM:SS", no zone) -- give it the Z that
// parseServerTime requires; an ISO string passes through. Anything else comes back null.
export function reportTime(value) {
  if (typeof value !== 'string' || !value) return null;
  const bare = value.match(/^(\d{4}-\d{2}-\d{2})[ T](\d{2}:\d{2}:\d{2})(\.\d+)?$/);
  return bare ? `${bare[1]}T${bare[2]}${bare[3] ?? ''}Z` : value;
}

// The report entry for a record peer (label first, then tunnel address), or null; undefined-safe.
export function reportPeerFor(peer, report) {
  if (!Array.isArray(report?.peers)) return null;
  const label = String(peer?.label ?? '').toLowerCase();
  const address = hostOf(peer?.address);
  return report.peers.find((p) => label && String(p?.label ?? '').toLowerCase() === label)
    ?? report.peers.find((p) => address && hostOf(p?.address) === address)
    ?? null;
}

// What to show for one phone: { source: 'report'|'devices', seenAt: iso|null, deviceLabel, device }.
// source 'report' = the report has a peers array (the single source: a peer it does not list, or lists with
// seenOverTunnel null, is "never"); 'devices' = the fallback over GET /api/devices rows.
export function peerSeen(peer, report, devices) {
  const device = deviceForPeer(peer, devices);
  if (Array.isArray(report?.peers)) {
    const entry = reportPeerFor(peer, report);
    const seenAt = entry?.seenOverTunnel ? reportTime(entry.seenOverTunnel) : null;
    const deviceLabel = seenAt ? (entry.deviceLabel ?? null) : null;
    return { source: 'report', seenAt, deviceLabel, device: device && device.label === deviceLabel ? device : null };
  }
  return { source: 'devices', seenAt: device?.lastUsedAt ?? null, deviceLabel: device?.label ?? null, device };
}

export function wgShowCommandOf(report) {
  return report?.wgShowCommand || `wg show ${report?.record?.tunnelName ?? 'kaarne'}`;
}

// "reachable over the tunnel" / "not reachable ..." plus the daemon's own note, from daemon.reachableOverTunnel / .note.
export function daemonReachNodes(report) {
  const dm = report?.daemon;
  if (!dm || typeof dm.reachableOverTunnel !== 'boolean') return [];
  return [
    badge(dm.reachableOverTunnel ? 'good' : 'warning', dm.reachableOverTunnel ? 'reachable over the tunnel' : 'not reachable over the tunnel'),
    dm.note ? el('span', { class: 'field-help remote-access-daemon-note' }, dm.note) : null,
  ];
}

function row(label, ...controls) {
  return el('div', { class: 'row st-row remote-access-row' },
    el('span', { class: 'lbl' }, label),
    el('span', { class: 'ctl' }, ...controls));
}

function wireguardRow(report) {
  const wg = report.wireguard;
  if (!wg) return null;
  if (!wg.found) {
    return row('WireGuard', badge('warning', 'not found'),
      el('span', { class: 'field-help' }, 'looked in C:\\Program Files\\WireGuard\\ and on PATH for wireguard.exe and wg.exe'));
  }
  return row('WireGuard', badge('good', wg.version ? `found · ${wg.version}` : 'found'),
    wg.path ? el('code', { class: 'mono' }, wg.path) : null);
}

function daemonRow(report) {
  const dm = report.daemon;
  if (!dm) return null;
  const where = [dm.bind, dm.port != null ? `port ${dm.port}` : null].filter(Boolean).join(' · ');
  return row('This daemon',
    el('code', { class: 'mono' }, where || '—'),
    dm.lanScope ? badge('info', `KAARNE_LAN_SCOPE=${dm.lanScope}`) : null,
    ...daemonReachNodes(report));
}

function tunnelsRow(report) {
  const tunnels = report.tunnels ?? [];
  const mine = tunnels.find((t) => t.isKaarne);
  const others = tunnels.filter((t) => !t.isKaarne);
  const parts = [];
  if (mine) parts.push(el('code', { class: 'mono' }, mine.name), badge(mine.serviceState === 'running' ? 'good' : 'warning', `service ${mine.serviceState ?? 'unknown'}`));
  else parts.push(el('span', {}, 'no kaarne tunnel'));
  if (others.length) {
    parts.push(el('span', { class: 'field-help' },
      `${others.length} other tunnel service${others.length === 1 ? '' : 's'} (${others.map((t) => t.name).join(', ')}, not kaarne's)`));
  }
  return row('Tunnels', ...parts);
}

function adapterText(report) {
  const a = report.adapter;
  return a?.present ? `adapter ${report.record?.tunnelName ?? 'kaarne'} · ${a.address ?? 'no address'}` : 'adapter absent';
}

// ---- the four states ---------------------------------------------------------------

function stateA() {
  return [
    el('div', { class: 'notice notice-info remote-access-install' },
      'Install WireGuard for Windows from ',
      el('a', { class: 'mono', href: WIREGUARD_INSTALL_URL, target: '_blank', rel: 'noopener noreferrer' }, 'wireguard.com/install'),
      ' (the official installer), then press Check again. ',
      el('strong', {}, 'Kaarne downloads and installs nothing'),
      ' — WireGuard stays your install, kaarne only detects it.'),
  ];
}

function stateB() {
  return [
    el('p', { class: 'field-help' },
      'The wizard generates the keys with your installed wg, renders the tunnel for this PC and one config per phone, ' +
      'and hands you the few steps only you can do (one Administrator click, the router, the phones).'),
  ];
}

function stateC(report) {
  const tunnel = (report.tunnels ?? []).find((t) => t.isKaarne);
  const service = serviceNameOf(tunnel, report.record?.tunnelName);
  const phones = report.record?.peers ?? [];
  return [
    phones.length
      ? row('Phones', el('span', {}, phones.map((p) => `${p.label} ${hostOf(p.address)}`).join(' · ')),
        el('span', { class: 'field-help' }, 'unreachable while the tunnel is down'))
      : null,
    el('div', { class: 'notice notice-warning remote-access-start' },
      'Start the ', el('strong', {}, report.record?.tunnelName ?? 'kaarne'),
      ' tunnel in the WireGuard app (Activate), or run ', el('code', { class: 'mono' }, `net start ${service}`),
      ' as Administrator. Kaarne cannot start it for you without elevation.'),
  ];
}

function phonesTable(report, devices, devicesError) {
  const peers = report.record?.peers ?? [];
  return dataTable({
    rows: peers,
    emptyText: 'No phone is set up for the tunnel yet.',
    columns: [
      { label: 'Phone', render: (p) => p.label },
      { label: 'Tunnel address', render: (p) => el('span', { class: 'mono' }, hostOf(p.address) || '—') },
      { label: 'Public key', render: (p) => el('span', { class: 'mono', title: p.publicKey ?? '' }, shortKey(p.publicKey) || '—') },
      { label: 'Seen over the tunnel', render: (p) => seenBadge(p, report, devices, devicesError) },
      { label: 'Paired device', render: (p) => pairedDevice(p, report, devices, devicesError) },
    ],
  });
}

function seenBadge(peer, report, devices, devicesError) {
  const seen = peerSeen(peer, report, devices);
  if (seen.seenAt) return badge('good', fmtAgo(seen.seenAt));
  // The report answered "never"; only the device-row fallback can be unknown (its list failed).
  return seen.source === 'devices' && devicesError ? el('span', { class: 'muted' }, '—') : badge('neutral', 'never');
}

function pairedDevice(peer, report, devices, devicesError) {
  const seen = peerSeen(peer, report, devices);
  if (!seen.deviceLabel) return el('span', { class: 'muted' }, seen.source === 'devices' && devicesError ? '—' : 'not paired yet');
  const device = seen.device;
  const who = device?.principal?.slug ?? device?.principal?.label;
  return el('span', {}, [seen.deviceLabel, who, device ? expiryText(device) : ''].filter(Boolean).join(' · '));
}

function stateD(report, devices, devicesError) {
  const command = wgShowCommandOf(report);
  const reach = daemonReachNodes(report);
  return [
    phonesTable(report, devices, devicesError),
    reach.length ? row('This daemon', ...reach) : null,
    el('p', { class: 'field-help remote-access-wgshow' },
      'Handshake age itself comes from ', el('code', { class: 'mono' }, command),
      ', which Windows allows Administrators only — run it in an elevated terminal if you need it. ' +
      'Kaarne never asks for elevation: "seen over the tunnel" is the last time a paired phone used kaarne from its tunnel address.',
      ' ', copyButton(command, 'Copy command')),
  ];
}

// renderRemoteAccess(container, ctx, {onSummary, onSetup, onRerender, onRemove}) — the hooks are seams: a caller (or a
// test) may pass its own; left out, they open the wizard (remoteAccessWizard.js, loaded on first use) in a host
// under the card: Set up… = the seven steps, Re-render configs… = the same steps pre-filled from the record,
// Remove remote access… = the remove plan. When the wizard closes the card re-reads the report.
export async function renderRemoteAccess(container, ctx, {
  onSummary = null, onSetup = null, onRerender = null, onRemove = null,
} = {}) {
  const me = ctx?.state?.me;
  if (!me?.isAdmin) { replace(container); return null; }

  const cardHost = el('div', {});
  const wizardHost = el('div', { class: 'remote-access-wizard-host' });
  replace(container, cardHost, wizardHost);

  async function launch(mode) {
    const wizard = await import('./remoteAccessWizard.js');
    wizard.openRemoteAccessWizard(wizardHost, ctx, { mode, report, onClose: () => { check(); } });
  }
  onSetup ??= () => launch('setup');
  onRerender ??= () => launch('rerender');
  onRemove ??= () => launch('remove');

  let report = null;
  let devices = [];
  let devicesError = false;
  let checkedAt = null;
  let failure = null;
  let checking = false;

  async function load({ fresh }) {
    failure = null;
    try {
      report = await api.get(REMOTE_ACCESS_PATH, { fresh });
    } catch (e) {
      report = null;
      failure = e;
    }
    devicesError = false;
    if (report?.state === 'tunnel_up') {
      try {
        devices = (await api.get('/api/devices', { fresh })).devices ?? [];
      } catch {
        devices = [];
        devicesError = true;
      }
    }
    checkedAt = new Date().toISOString();
    onSummary?.(report ? remoteAccessSummary(report.state) : 'remote access: unavailable');
  }

  async function check() {
    if (checking) return;
    checking = true;
    draw();
    try { await load({ fresh: true }); } finally { checking = false; }
    draw();
  }

  function checkButton() {
    const btn = el('button', { class: 'btn btn-small', type: 'button', onclick: () => { check(); } }, 'Check again');
    btn.disabled = checking;
    return btn;
  }

  function actions(state) {
    const setup = el('button', { class: 'btn btn-primary btn-small', type: 'button', onclick: () => onSetup() }, 'Set up remote access…');
    if (state === 'not_installed') {
      setup.disabled = true;
      return [setup, checkButton(),
        el('a', { class: 'btn btn-small', href: WIREGUARD_INSTALL_URL, target: '_blank', rel: 'noopener noreferrer' }, 'Open wireguard.com/install ↗')];
    }
    if (state === 'installed_no_tunnel') return [setup, checkButton()];
    return [checkButton(),
      el('button', { class: 'btn btn-small', type: 'button', onclick: () => onRerender() }, 'Re-render configs…'),
      el('button', { class: 'btn btn-small btn-danger', type: 'button', onclick: () => onRemove() }, 'Remove remote access…')];
  }

  function draw() {
    if (!report) {
      replace(cardHost, titledSection({
        key: 'remote-access', title: 'Remote access',
        body: el('div', { class: 'remote-access' },
          failure ? errorNotice(failure) : loading(),
          el('div', { class: 'actions' }, checkButton())),
      }));
      return;
    }
    const state = REMOTE_ACCESS_STATES.includes(report.state) ? report.state : null;
    const chips = [badge(STATE_TONES[state] ?? 'neutral', STATE_LABELS[state] ?? 'unknown state')];
    const sum = [];
    if (state === 'tunnel_up') {
      sum.push(adapterText(report));
      if (report.record?.port != null) sum.push(`UDP ${report.record.port}`);
    }
    if (checkedAt) sum.push(`checked ${fmtAgo(checkedAt)}`);

    const detail = state === 'not_installed' ? stateA()
      : state === 'installed_no_tunnel' ? stateB()
        : state === 'tunnel_down' ? stateC(report)
          : state === 'tunnel_up' ? stateD(report, devices, devicesError)
            : [notice('warning', `The daemon reported an unknown remote-access state (${JSON.stringify(report.state)}).`)];

    // Detection rows come first for A–C; D leads with the phones.
    const facts = state === 'tunnel_up' ? [] : [
      wireguardRow(report),
      state === 'tunnel_down' ? tunnelsRow(report) : null,
      state === 'installed_no_tunnel' ? tunnelsRow(report) : null,
      state === 'tunnel_down' ? row('Adapter', el('span', {}, adapterText(report))) : null,
      daemonRow(report),
    ];

    replace(cardHost, titledSection({
      key: 'remote-access', title: 'Remote access',
      chips,
      body: el('div', { class: `remote-access remote-access-${state ?? 'unknown'}`, 'data-state': state ?? 'unknown' },
        el('p', { class: 'field-help remote-access-sum' }, sum.join(' · ')),
        state === 'not_installed'
          ? el('p', { class: 'field-help' },
            'Reach this kaarne from the phone when you are away from home, through a WireGuard tunnel you own. ' +
            'Nothing leaves your machine to a third party; the phone keeps using the same page it uses on the Wi-Fi.')
          : null,
        ...facts, ...detail,
        el('div', { class: 'actions remote-access-actions' }, ...actions(state))),
    }));
  }

  replace(cardHost, loading());
  await load({ fresh: false });
  draw();
  return { get report() { return report; }, check };
}
