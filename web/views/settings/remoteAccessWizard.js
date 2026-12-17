// SPDX-License-Identifier: AGPL-3.0-or-later
// The "Set up remote access" wizard: seven steps from "is this daemon reachable at
// all" to "the phone connected from mobile data". Launched from the
// Remote access card (remoteAccess.js: Set up… / Re-render configs… / Remove remote access…).
//
//   1 Check               reads GET /api/instance/remote-access; STOPS (never changes the bind) when WireGuard is
//                         missing, the OS is not Windows (Windows-only proof of concept) or the daemon listens
//                         on loopback only.
//   2 Phones & addresses  Android / Linux-phone labels, subnet, port, endpoint host, the router's WAN address ->
//                         classify (the same rules offline): cgnat STOPS; Next POSTs the key session.
//   3 PC tunnel           the PC config with its key MASKED; Kaarne writes the temp file and opens the
//                         WireGuard app (install), the user imports it, then presses "delete the file" (cleanup)
//                         and the step shows the install's tempFile flag; polls the report until the adapter is up. No UAC-child button.
//   4 Firewall & router   the exact netsh line with Copy, the rule's presence, the router checklist.
//   5 / 6 Phones          5 = Android: the WireGuard QR; 6 = Linux phone: copyable fields, Reveal for the private key,
//                         a QR of the plain text for the Camera app. Each then goes on to a pairing panel with the PC
//                         address prefilled to <tunnel address>:<daemon port> (PC_ADDRESS_KEY, which devices.js reads).
//   7 Done                the status, and "turn Wi-Fi off and open Kaarne on the phone".
//
// PRIVATE KEYS: a phone's config is fetched ONCE per visit of its step with api.getText (never
// cached), turned into a QR and a masked <pre> at once, and the local text is dropped. The bare secrets of a visit live
// in ONE place, `held` ({nav, configText, privateKey}): configText on steps 5 and 6 for "Download <PHONE_CONFIG_FILE>"
// (the same text as the QR, saved by the browser, never sent or stored), privateKey on step 6 only (for
// Reveal / Copy). `held` is cleared -- and the DOM that showed it replaced -- the moment the step is left (leave(): Back,
// Next, Start over, Cancel) or its pairing panel opens, and it is tagged with the visit's nav token, so a button kept
// from an earlier visit reads nothing (heldFor). The pairing panel never shares a screen with the WireGuard QR (an
// explicit "I scanned it" gate). Nothing here writes a key to localStorage or the URL.
//
// Admin only (renders nothing otherwise). Built from the kit and existing classes only.

import { api, friendlyMessage } from '../../api.js';
import { el, replace, notice, badge, copyButton, codeBlock, fmtAgo, fmtDateTime } from '../../dom.js';
import { titledSection } from './subPanel.js'; // Header bar above, one titleless card below
import { field } from '../../ui/form.js';
import { loading, errorNotice } from '../../ui/states.js';
import { pref } from '../../ui/prefs.js';
import {
  PC_ADDRESS_KEY, qrMatrix, qrSvg, pairingUrl, pairingAddress, parseNetworkAddress, isLoopbackHost, fmtRemaining,
} from './devices.js';
import { deviceForPeer, peerSeen, daemonReachNodes, wgShowCommandOf } from './remoteAccess.js';

export const REPORT_PATH = '/api/instance/remote-access';
export const SESSION_PATH = `${REPORT_PATH}/session`;
export const CLASSIFY_PATH = `${REPORT_PATH}/classify-wan`;
export const REMOVE_PLAN_PATH = `${REPORT_PATH}/remove-plan`;
export const RECORD_PATH = `${REPORT_PATH}/record`;

export const STEPS = [
  { n: 1, key: 'check', title: 'Check' },
  { n: 2, key: 'phones', title: 'Phones & addresses' },
  { n: 3, key: 'tunnel', title: 'PC tunnel' },
  { n: 4, key: 'firewall', title: 'Firewall & router' },
  { n: 5, key: 'android', title: 'Phone 1 — Android' },
  { n: 6, key: 'linux', title: 'Phone 2 — Linux' },
  { n: 7, key: 'done', title: 'Done' },
];

export const DEFAULT_SUBNET = '10.77.0.0/24';
export const DEFAULT_PORT = '51820';
export const DEFAULT_DAEMON_PORT = 8779;
export const FIREWALL_RULE_NAME = 'Kaarne mobile over WireGuard'; // The one rule name
export const LABEL_RE = /^[A-Za-z0-9._-]{1,32}$/; // the daemon's phone-label set: the same characters, checked here first
export const PRIVATE_KEY_MASK = `${'•'.repeat(43)}=`;

// The wizard never changes the bind itself.
export const LOOPBACK_STOP_TEXT =
  'This kaarne listens on 127.0.0.1 only, so no phone can reach it — not on the Wi-Fi and not through a tunnel. ' +
  'Start the daemon with KAARNE_HTTP_BIND=0.0.0.0 and KAARNE_LAN_SCOPE=mobile (in the console that runs scripts/dev/run-live-server.bat: ' +
  '"set KAARNE_HTTP_BIND=0.0.0.0", "set KAARNE_LAN_SCOPE=mobile", then scripts/dev/run-live-server.bat), restart it, and press Check again. ' +
  'The wizard never changes the bind itself.';
export const CGNAT_STOP_TEXT =
  'Your connection is behind CGNAT. A WireGuard server at home is not reachable from outside. The wizard stops here; ' +
  'the fallback is a hosted tunnel (e.g. Tailscale), which kaarne does not set up.';

// ---- pure helpers ------------------------------------------------------------------

const DOTTED = /^(\d{1,3})\.(\d{1,3})\.(\d{1,3})\.(\d{1,3})$/;
const octets = (text) => {
  const m = String(text ?? '').trim().match(DOTTED);
  if (!m) return null;
  const o = m.slice(1).map(Number);
  return o.every((n) => n <= 255) ? o : null;
};

/** Offline WAN classifier (the daemon's rules): public | cgnat (100.64.0.0/10) | private (RFC 1918) | invalid. */
export function classifyWan(address) {
  const o = octets(address);
  if (!o) return 'invalid';
  const [a, b] = o;
  if (a === 100 && b >= 64 && b <= 127) return 'cgnat';
  if (a === 10 || (a === 172 && b >= 16 && b <= 31) || (a === 192 && b === 168)) return 'private';
  if (a === 0 || a === 127 || a >= 224 || (a === 169 && b === 254)) return 'invalid';
  return 'public';
}

/** "10.77.0.0/24" is acceptable: four octets and a prefix of 8..30. */
export function validSubnet(text) {
  const m = String(text ?? '').trim().match(/^(\d{1,3}\.\d{1,3}\.\d{1,3}\.\d{1,3})\/(\d{1,2})$/);
  return Boolean(m && octets(m[1]) && Number(m[2]) >= 8 && Number(m[2]) <= 30);
}

export const validPort = (text) => /^\d{1,5}$/.test(String(text).trim()) && Number(text) >= 1 && Number(text) <= 65535;
export const validEndpointHost = (text) => /^[A-Za-z0-9]([A-Za-z0-9.-]{0,251}[A-Za-z0-9])?$/.test(String(text ?? '').trim());

export const hostOf = (address) => String(address ?? '').replace(/\/\d+$/, '');

/** One-line netsh add-rule command (the same text the firewall step renders; Copy copies this). */
export function netshAddRule(port, subnet, { multiline = false } = {}) {
  const sep = multiline ? ' ^\n  ' : ' ';
  return [`netsh advfirewall firewall add rule name="${FIREWALL_RULE_NAME}"`,
    `dir=in action=allow protocol=TCP localport=${port}`, `remoteip=${subnet} profile=any`].join(sep);
}
export const netshDeleteRule = () => `netsh advfirewall firewall delete rule name="${FIREWALL_RULE_NAME}"`;

/** Replace the PrivateKey line of a WireGuard config with the mask. */
export function maskPrivateKey(text) {
  return String(text).replace(/^(\s*PrivateKey\s*=\s*).*$/gim, `$1${PRIVATE_KEY_MASK}`);
}

/** A phone config -> the fields step 6 shows. Pure text parsing; the private key is returned, never logged. */
export function parseWireguardConfig(text) {
  const value = (name) => String(text).match(new RegExp(`^\\s*${name}\\s*=\\s*(.*?)\\s*$`, 'im'))?.[1] ?? '';
  return {
    privateKey: value('PrivateKey'), address: value('Address'), peerPublicKey: value('PublicKey'),
    endpoint: value('Endpoint'), allowedIps: value('AllowedIPs'), keepalive: value('PersistentKeepalive'),
  };
}

/** Save the phone config text as a file the browser downloads. Reuses the text of this step visit: no second request. */
export function savePhoneConfigFile(text) {
  const url = URL.createObjectURL(new Blob([text], { type: 'text/plain;charset=utf-8' }));
  const a = el('a', { href: url, download: PHONE_CONFIG_FILE, hidden: true });
  document.body.append(a);
  a.click();
  a.remove();
  setTimeout(() => URL.revokeObjectURL(url), 1000);
}
export const PHONE_CONFIG_FILE = 'kaarne-phone.conf';

export function isLoopbackBind(bind) {
  const b = String(bind ?? '').trim().replace(/^\[|\]$/g, '');
  return b !== '' && isLoopbackHost(b) && !/^(0\.0\.0\.0|::)$/.test(b);
}

// The remove-plan -> the lines to show. Tolerates a bare array, {lines}, or named command fields.
export function removePlanLines(plan) {
  const lines = Array.isArray(plan) ? plan : (plan?.lines ?? [plan?.uninstallCommand, plan?.firewallCommand]);
  const clean = lines.filter((l) => typeof l === 'string' && l.trim());
  return clean.length ? clean : ['"C:\\Program Files\\WireGuard\\wireguard.exe" /uninstalltunnelservice kaarne', netshDeleteRule()];
}

// A label from an older record that falls outside the daemon's character set is carried over with '-' for the odd ones.
const safeLabel = (label, fallback) => (label ? String(label).replace(/[^A-Za-z0-9._-]/g, '-').slice(0, 32) : fallback);

const code = (text) => el('div', { class: 'code-block' }, el('pre', {}, text));

// ---- the wizard ---------------------------------------------------------------------

function stepAfter(n, form) {
  let next = n + 1;
  if (next === 5 && !form.android.on) next += 1;
  if (next === 6 && !form.linux.on) next += 1;
  return next;
}
function stepBefore(n, form) {
  let prev = n - 1;
  if (prev === 6 && !form.linux.on) prev -= 1;
  if (prev === 5 && !form.android.on) prev -= 1;
  return prev;
}

/**
 * openRemoteAccessWizard(host, ctx, {mode, report, onClose, pollMs}) -> handle | null
 *   mode: 'setup' (default) | 'rerender' (step 2 pre-filled from the record) | 'remove'
 *   onClose(): called once when the wizard is dismissed or finished (the card re-checks itself).
 */
export function openRemoteAccessWizard(host, ctx, { mode = 'setup', report = null, onClose = () => {}, pollMs = 3000 } = {}) {
  const me = ctx?.state?.me;
  if (!me?.isAdmin) { replace(host); return null; }
  if (mode === 'remove') return openRemove(host, { onClose });

  const pcAddressPref = pref(PC_ADDRESS_KEY);
  const record = report?.record ?? null;
  const st = {
    step: 1,
    nav: 0, // bumped on every navigation: a late response for a step already left is dropped
    report: null,
    form: {
      android: { on: true, label: safeLabel(record?.peers?.[0]?.label, 'Android') },
      linux: { on: record ? Boolean(record.peers?.[1]) : true, label: safeLabel(record?.peers?.[1]?.label, 'Linux-phone') },
      subnet: record?.subnet ?? DEFAULT_SUBNET,
      port: String(record?.port ?? DEFAULT_PORT),
      endpointHost: record?.endpointHost ?? '',
      wan: '',
    },
    wanClass: null,
    session: null,
    install: null, // {path, expiresAt} once the install wrote the temp file
    fileRemoved: null,
    held: null, // {nav, configText, privateKey} -- the phone steps' bare secrets of ONE visit, cleared on leaving
    timer: null,
    closed: false,
  };

  // ---- frame ----

  const sessionUrl = (rest = '') => `${SESSION_PATH}/${st.session.sessionId}${rest}`;

  function stopPolling() {
    if (st.timer != null) { clearInterval(st.timer); st.timer = null; }
  }

  function leave() {
    stopPolling();
    st.held = null; // the only place a bare private key can live (steps 5/6's download, step 6's Reveal / Copy)
    st.nav += 1;
  }

  // The held secrets of the visit `token`, or null: a handler kept from an earlier visit never reads a later one's.
  function heldFor(token) {
    return st.held && st.held.nav === token ? st.held : null;
  }

  async function discardSession() {
    const id = st.session?.sessionId;
    st.session = null;
    if (!id) return;
    try { await api.del(`${SESSION_PATH}/${id}`); } catch { /* already expired or gone: the keys are gone either way */ }
  }

  function stepper() {
    return el('div', { class: 'chip-row remote-access-stepper', role: 'list' }, STEPS.map((s) => {
      const skipped = (s.n === 5 && !st.form.android.on) || (s.n === 6 && !st.form.linux.on);
      const tone = skipped ? 'neutral' : s.n < st.step ? 'good' : s.n === st.step ? 'info' : 'neutral';
      return el('span', { class: 'remote-access-step', role: 'listitem', 'data-step': String(s.n), 'aria-current': s.n === st.step ? 'step' : null },
        badge(tone, `${s.n} ${s.title}${skipped ? ' (skipped)' : ''}`));
    }));
  }

  // nav({back, startOver, next:{label, disabled, onClick}})
  function navBar({ back = true, startOver = true, next = null, extra = [] } = {}) {
    const backBtn = el('button', { class: 'btn', type: 'button', onclick: () => { goBack(); } }, '◂ Back');
    const startBtn = el('button', { class: 'btn', type: 'button', onclick: () => { startAgain(); } }, 'Start over (discard keys)');
    const cancelBtn = el('button', { class: 'btn', type: 'button', onclick: () => { close(); } }, 'Cancel');
    let nextBtn = null;
    if (next) {
      nextBtn = el('button', { class: 'btn btn-primary', type: 'button', onclick: () => { next.onClick(); } }, next.label);
      nextBtn.disabled = Boolean(next.disabled);
    }
    return el('div', { class: 'actions remote-access-nav' },
      back && st.step > 1 ? backBtn : null,
      startOver && st.step > 1 ? startBtn : null,
      ...extra, cancelBtn, nextBtn);
  }

  function paint(...bodyNodes) {
    replace(host, titledSection({
      key: 'remote-access-wizard', title: 'Set up remote access',
      chips: [badge('info', `step ${st.step} of 7`)],
      body: el('div', { class: 'remote-access-wizard', 'data-step': String(st.step) }, stepper(), ...bodyNodes),
    }));
  }

  function row(label, ...controls) {
    return el('div', { class: 'row st-row remote-access-row' },
      el('span', { class: 'lbl' }, label), el('span', { class: 'ctl' }, ...controls));
  }


  async function go(n) {
    leave();
    st.step = n;
    const token = st.nav;
    const render = { 1: stepCheck, 2: stepPhones, 3: stepTunnel, 4: stepFirewall, 5: () => stepPhone('android'), 6: () => stepPhone('linux'), 7: stepDone }[n];
    try { await render(token); } catch (e) {
      if (token === st.nav) paint(errorNotice(e), navBar({ startOver: false }));
    }
  }

  function goBack() {
    const prev = stepBefore(st.step, st.form);
    if (prev < 1) return;
    if (prev === 2 && st.session) {
      // Back from the tunnel step discards the keys (the design's Undo for step 2), unless a tunnel file was written.
      if (st.install) return;
      discardSession().then(() => go(2));
      return;
    }
    go(prev);
  }

  async function startAgain() {
    await discardSession();
    st.install = null;
    st.fileRemoved = null;
    go(1);
  }

  async function close() {
    if (st.closed) return;
    st.closed = true;
    leave();
    await discardSession();
    replace(host);
    onClose();
  }

  // ---- step 1: Check ----

  async function stepCheck(token) {
    paint(loading('Reading this machine…'));
    let r;
    try { r = await api.get(REPORT_PATH, { fresh: true }); } catch (e) {
      if (token !== st.nav) return;
      paint(errorNotice(e), el('div', { class: 'actions' }, el('button', { class: 'btn', type: 'button', onclick: () => { go(1); } }, 'Check again'),
        el('button', { class: 'btn', type: 'button', onclick: () => { close(); } }, 'Cancel')));
      return;
    }
    if (token !== st.nav) return;
    st.report = r;
    const wg = r.wireguard;
    const dm = r.daemon;
    const stops = [];
    if (!wg?.found) stops.push(notice('warning', 'WireGuard was not found on this machine. Install it from wireguard.com/install, then press Check again. Kaarne downloads and installs nothing.'));
    else if (r.os && r.os !== 'windows') {
      stops.push(notice('warning', 'Setting up the PC tunnel from here is Windows-only for now. Kaarne detects WireGuard on this machine, but the wizard does not install or configure it.'));
    }
    if (dm && isLoopbackBind(dm.bind)) stops.push(notice('critical', LOOPBACK_STOP_TEXT));
    const mine = (r.tunnels ?? []).find((t) => t.isKaarne);
    const rows = [
      row('WireGuard', wg?.found ? badge('good', wg.version ? `found · ${wg.version}` : 'found') : badge('warning', 'not found'),
        wg?.path ? el('code', { class: 'mono' }, wg.path) : null),
      row('Kaarne tunnel', mine ? el('span', {}, `${mine.name} · service ${mine.serviceState ?? 'unknown'}`) : el('span', { class: 'muted' }, 'none yet')),
      row('This daemon', dm
        ? el('span', {}, el('code', { class: 'mono' }, [dm.bind, dm.port != null ? `port ${dm.port}` : null].filter(Boolean).join(' · ')),
          dm.lanScope ? ' ' : null, dm.lanScope ? badge(dm.lanScope === 'mobile' ? 'good' : 'warning', `KAARNE_LAN_SCOPE=${dm.lanScope}`) : null)
        : el('span', { class: 'muted' }, 'bind unknown')),
      row('Operating system', el('span', {}, r.os === 'windows' ? 'Windows — the tunnel install needs one Administrator confirmation (step 3)' : (r.os ?? 'unknown'))),
    ];
    const lanWarn = dm && !isLoopbackBind(dm.bind) && dm.lanScope && dm.lanScope !== 'mobile'
      ? notice('warning', `KAARNE_LAN_SCOPE=${dm.lanScope}: a tunnel peer would reach more than the phone surface. Set KAARNE_LAN_SCOPE=mobile and restart the daemon.`) : null;
    paint(
      el('div', { class: 'remote-access-check' }, ...rows),
      ...stops, lanWarn,
      navBar({
        back: false,
        extra: [el('button', { class: 'btn', type: 'button', onclick: () => { go(1); } }, 'Check again')],
        next: { label: 'Next ▸', disabled: stops.length > 0, onClick: () => go(2) },
      }));
  }

  // ---- step 2: Phones & addresses ----

  async function stepPhones(token) {
    const f = st.form;
    const androidBox = el('input', { type: 'checkbox', 'aria-label': 'Android phone', checked: f.android.on });
    const linuxBox = el('input', { type: 'checkbox', 'aria-label': 'Linux phone', checked: f.linux.on });
    const androidLabel = el('input', { type: 'text', class: 'mono', 'aria-label': 'Android label', value: f.android.label, autocomplete: 'off', spellcheck: 'false' });
    const linuxLabel = el('input', { type: 'text', class: 'mono', 'aria-label': 'Linux phone label', value: f.linux.label, autocomplete: 'off', spellcheck: 'false' });
    const subnet = el('input', { type: 'text', class: 'mono', 'aria-label': 'Tunnel subnet', value: f.subnet, autocomplete: 'off' });
    const port = el('input', { type: 'text', class: 'mono', 'aria-label': 'Listen port', value: f.port, autocomplete: 'off' });
    const endpoint = el('input', { type: 'text', class: 'mono', 'aria-label': 'Endpoint host', value: f.endpointHost, placeholder: 'home.example.net', autocomplete: 'off', spellcheck: 'false' });
    const wan = el('input', { type: 'text', class: 'mono', 'aria-label': 'Router WAN address', value: f.wan, placeholder: '203.0.113.7', autocomplete: 'off' });
    const wanResult = el('div', { class: 'remote-access-wan', 'aria-live': 'polite' });
    const problems = el('div', { class: 'remote-access-problems', 'aria-live': 'polite' });
    let nextBtn = null;

    const sync = () => {
      f.android = { on: androidBox.checked === true, label: androidLabel.value.trim() };
      f.linux = { on: linuxBox.checked === true, label: linuxLabel.value.trim() };
      f.subnet = subnet.value.trim();
      f.port = port.value.trim();
      f.endpointHost = endpoint.value.trim();
      f.wan = wan.value.trim();
    };

    function drawWan() {
      if (st.wanClass === 'cgnat') replace(wanResult, badge('critical', 'CGNAT'), notice('critical', CGNAT_STOP_TEXT));
      else if (st.wanClass === 'public') replace(wanResult, badge('good', 'public — port forwarding will work'));
      else if (st.wanClass === 'private') {
        replace(wanResult, badge('warning', 'private — a second router in front of yours'),
          el('p', { class: 'field-help' }, 'This is an address from inside another network: forward UDP on both routers.'));
      } else if (st.wanClass === 'invalid') replace(wanResult, badge('critical', 'not a usable IPv4 address'));
      else replace(wanResult);
      if (nextBtn) nextBtn.disabled = st.wanClass === 'cgnat';
    }

    async function classify() {
      sync();
      if (!f.wan) { st.wanClass = null; drawWan(); return null; }
      let cls;
      try { cls = (await api.post(CLASSIFY_PATH, { address: f.wan }))?.class; } catch { cls = null; }
      if (!['public', 'cgnat', 'private', 'invalid'].includes(cls)) cls = classifyWan(f.wan); // older daemon: same rules, offline
      st.wanClass = cls;
      drawWan();
      return cls;
    }

    async function submit() {
      sync();
      const issues = [];
      const picked = [f.android.on ? f.android : null, f.linux.on ? f.linux : null].filter(Boolean);
      if (!picked.length) issues.push('Tick at least one phone.');
      for (const p of picked) if (!LABEL_RE.test(p.label)) issues.push(`"${p.label}" is not a usable phone label: 1-32 letters, digits, "." "_" or "-".`);
      if (picked.length === 2 && picked[0].label.toLowerCase() === picked[1].label.toLowerCase()) issues.push('The two phones need different labels.');
      if (!validSubnet(f.subnet)) issues.push('The subnet must look like 10.77.0.0/24.');
      if (!validPort(f.port)) issues.push('The listen port must be a number from 1 to 65535.');
      if (!validEndpointHost(f.endpointHost)) issues.push('Type the endpoint host: a DDNS name or your public IP address (letters, digits, "." and "-" only).');
      if (!f.wan) issues.push('Type the router\'s WAN address from its status page, so kaarne can check it is reachable from outside.');
      if (issues.length) { replace(problems, notice('critical', ...issues.flatMap((t, i) => (i ? [el('br'), t] : [t])))); return; }
      replace(problems);
      const cls = await classify();
      if (cls === 'cgnat') return; // the stop is on screen
      if (cls === 'invalid') { replace(problems, notice('critical', 'The WAN address is not a usable IPv4 address.')); return; }
      nextBtn.disabled = true;
      try {
        await discardSession(); // a second Next replaces the keys of the first
        const created = await api.post(SESSION_PATH, {
          phones: picked.map((p) => p.label), subnet: f.subnet, port: Number(f.port), endpointHost: f.endpointHost,
        });
        if (token !== st.nav) { await api.del(`${SESSION_PATH}/${created.sessionId}`).catch(() => {}); return; }
        st.session = created;
        st.install = null;
        st.fileRemoved = null;
        await go(3);
      } catch (e) {
        replace(problems, notice('critical', friendlyMessage(e)));
        nextBtn.disabled = false;
      }
    }

    wan.addEventListener('change', () => { classify(); });

    const bar = navBar({ next: { label: 'Next ▸', disabled: st.wanClass === 'cgnat', onClick: submit } });
    nextBtn = [...bar.querySelectorAll('button')].find((b) => b.textContent === 'Next ▸');

    paint(
      el('p', { class: 'field-help' }, 'Add every phone now: each one is a [Peer] in the PC tunnel, and changing the PC tunnel later means the Administrator step again.'),
      row('Android', androidBox, androidLabel, el('span', { class: 'field-help' }, 'the official WireGuard app, imports by QR')),
      row('Linux phone', linuxBox, linuxLabel, el('span', { class: 'field-help' }, 'Settings → VPN → WireGuard (Sailfish OS), typed or pasted')),
      field('Tunnel subnet', subnet, { help: 'PC .1, phones .2 and .3' }),
      field('Listen port (UDP)', port, { help: 'the router forwards it in step 4' }),
      field('Endpoint host', endpoint, { help: 'a DDNS name you set up at your router, or your public IP address (which changes)' }),
      field('Router WAN address', wan, {
        help: 'Copy it from your router\'s status page. Kaarne classifies it offline: 100.64.0.0/10 is CGNAT (the ISP shares one address — no port can be forwarded), 10.x / 172.16–31.x / 192.168.x is a second router in front of yours.',
      }),
      wanResult, problems,
      el('p', { class: 'field-help' }, 'On Next, kaarne runs your installed wg to make a key pair for the PC and one per phone. The private keys stay in the daemon\'s memory for this wizard run; Back discards them.'),
      bar);
    drawWan();
  }

  // ---- step 3: PC tunnel ----

  async function stepTunnel(token) {
    paint(loading('Rendering the PC tunnel…'));
    let masked;
    try { masked = await api.getText(sessionUrl('/pc/config')); } catch (e) {
      if (token !== st.nav) return;
      paint(errorNotice(e), navBar());
      return;
    }
    if (token !== st.nav) return;
    const body = el('div', { class: 'remote-access-tunnel' });
    const status = el('div', { class: 'remote-access-tunnel-status', 'aria-live': 'polite' });
    const installHost = el('div', { class: 'remote-access-install' });
    const errorHost = el('div', { 'aria-live': 'polite' });
    let nextBtn = null;
    let busy = false;

    const adapterUp = () => st.report?.adapter?.present === true || st.report?.state === 'tunnel_up';
    const tempPresent = () => st.report?.tempFile?.present;

    function drawStatus() {
      const bits = [adapterUp()
        ? badge('good', `adapter ${st.report?.record?.tunnelName ?? 'kaarne'} · ${st.report?.adapter?.address ?? 'up'}`)
        : badge('neutral', `waiting for adapter kaarne · ${hostOf(st.session.pcAddress)}`)];
      // The report's tempFile is the truth: a file the daemon still sees is never shown as removed.
      if (tempPresent() === true) bits.push(badge(st.install ? 'warning' : 'critical', '✗ still on disk'));
      else if (st.fileRemoved === true || tempPresent() === false) bits.push(badge('good', '✓ file removed'));
      replace(status, ...bits);
      if (nextBtn) nextBtn.disabled = !adapterUp();
    }

    function drawInstall() {
      const write = el('button', { class: 'btn btn-primary', type: 'button' }, 'Write the file and open WireGuard');
      const cleanup = el('button', { class: 'btn', type: 'button' }, 'I have imported it — delete the file');
      const check = el('button', { class: 'btn', type: 'button' }, 'Check the tunnel');
      write.disabled = busy;
      cleanup.disabled = busy || !st.install;
      write.addEventListener('click', async () => {
        busy = true; drawInstall();
        try {
          const res = await api.post(sessionUrl('/install'));
          st.install = { path: res?.path ?? '', expiresAt: res?.expiresAt ?? null };
          st.fileRemoved = null;
          replace(errorHost);
          await refresh();
        } catch (e) { replace(errorHost, notice('critical', friendlyMessage(e))); }
        busy = false; drawInstall();
      });
      cleanup.addEventListener('click', async () => {
        busy = true; drawInstall();
        try {
          const res = await api.post(sessionUrl('/install/cleanup'));
          // Real reply: {deleted, tempFile:{present}, recordWritten, recordReason?}. Removed only when the daemon says the
          // file is gone (tempFile.present === false) or, with no tempFile in the reply, that it deleted it.
          st.fileRemoved = res?.tempFile?.present === false || (res?.tempFile?.present == null && res?.deleted === true);
          if (st.fileRemoved) replace(errorHost);
          else {
            replace(errorHost, notice('warning', `The file is still on disk${st.install?.path ? ` (${st.install.path})` : ''}. ` +
              'Close the WireGuard import dialog, then press the delete button again, or delete the file yourself. ' +
              (st.install?.expiresAt ? `Kaarne also removes it automatically at ${fmtDateTime(st.install.expiresAt)}.` : '')));
          }
          await refresh();
        } catch (e) { replace(errorHost, notice('critical', friendlyMessage(e))); }
        busy = false; drawInstall();
      });
      check.addEventListener('click', () => { refresh(); });
      replace(installHost,
        el('h3', {}, 'Install it — one Administrator confirmation'),
        el('p', { class: 'field-help' },
          'Kaarne writes kaarne.conf to a file only your user can read, then opens the WireGuard app. In the app: Add Tunnel → Import tunnel(s) from file → ' +
          'pick that file → Windows asks for Administrator once → Activate. Press the second button when you are done: the file is deleted, and kaarne checks that it is gone.'),
        st.install
          ? el('p', { class: 'field-help' }, 'File: ', el('code', { class: 'mono' }, st.install.path),
            st.install.expiresAt ? `  · removed automatically at ${fmtDateTime(st.install.expiresAt)}` : '')
          : null,
        el('div', { class: 'actions' }, write, cleanup, check),
        el('p', { class: 'field-help' }, 'WireGuard keeps the key encrypted (DPAPI) from then on. Kaarne keeps only public data in remote-access.json.'));
      const backBtn = [...host.querySelectorAll('button')].find((b) => b.textContent === '◂ Back');
      if (backBtn) backBtn.disabled = Boolean(st.install); // the keys must match the tunnel being imported
      if (token === st.nav) drawStatus();
    }

    async function refresh() {
      try { st.report = await api.get(REPORT_PATH, { fresh: true }); } catch { /* keep the last report; the next poll retries */ }
      if (token === st.nav) drawStatus();
    }

    body.append(
      el('h3', {}, 'kaarne.conf — rendered for this PC'),
      code(masked),
      el('p', { class: 'field-help' }, 'The private key is masked here and shown nowhere else. No DNS, no forwarding: the phones reach the tunnel address and nothing else through this PC.'),
      installHost, errorHost, status);
    const bar = navBar({ next: { label: 'Next ▸', disabled: true, onClick: () => go(4) } });
    nextBtn = [...bar.querySelectorAll('button')].find((b) => b.textContent === 'Next ▸');
    // Back is refused once a temp file was written (the keys must match the tunnel being imported).
    paint(body, bar);
    drawInstall();
    stopPolling();
    st.timer = setInterval(() => { if (token === st.nav) refresh(); }, pollMs);
    st.timer.unref?.(); // Node (tests) only
    await refresh();
  }

  // ---- step 4: Firewall & router ----

  async function stepFirewall(token) {
    const daemonPort = st.report?.daemon?.port ?? DEFAULT_DAEMON_PORT;
    const subnet = st.session.subnet;
    const line = netshAddRule(daemonPort, subnet);
    const ruleHost = el('span', { class: 'remote-access-rule', 'aria-live': 'polite' });
    const drawRule = () => {
      const state = st.report?.firewallRule?.state;
      replace(ruleHost, state === 'present' ? badge('good', 'present')
        : state === 'absent' ? badge('warning', 'not yet')
          : badge('neutral', st.report?.firewallRule?.reason ?? 'not checked'));
    };
    const check = el('button', { class: 'btn btn-small', type: 'button', onclick: async () => {
      try { st.report = await api.get(REPORT_PATH, { fresh: true }); } catch { /* keep */ }
      if (token === st.nav) drawRule();
    } }, 'Check again');
    paint(
      el('h3', {}, 'Windows Firewall — let the phones reach kaarne through the tunnel'),
      code(netshAddRule(daemonPort, subnet, { multiline: true })),
      el('div', { class: 'actions' }, copyButton(line, 'Copy'),
        el('span', { class: 'field-help' }, 'Run it in a Command Prompt opened as Administrator. profile=any: Windows files the tunnel adapter under "Public".')),
      el('p', {}, 'Rule present: ', ruleHost, ' ', check, ' ', el('span', { class: 'field-help' }, '(read with netsh … show rule, no elevation)')),
      el('p', { class: 'field-help' },
        `UDP ${st.session.port} inbound: WireGuard's tunnel service permits its own socket through the Windows Filtering Platform, so usually no rule is needed. ` +
        `If no handshake ever arrives in step 7, add: netsh advfirewall firewall add rule name="WireGuard kaarne" dir=in action=allow protocol=UDP localport=${st.session.port}`),
      el('h3', {}, 'Your router — only you can do this'),
      el('ol', { class: 'remote-access-router' },
        el('li', {}, `Port forwarding / NAT: UDP ${st.session.port} → this PC's LAN address (ipconfig shows it). Give this PC a fixed LAN address (a DHCP reservation) so the forward keeps pointing at it.`),
        el('li', {}, `Dynamic DNS: make ${st.session.endpointHost} follow your public address (the router's DDNS client, or a small updater).`),
        el('li', {}, `Nothing else: no TCP ${daemonPort} forward — kaarne is reached only inside the tunnel.`)),
      notice('info', 'Kaarne cannot see your router. The proof that both are right is a handshake from a phone on mobile data (step 7).'),
      navBar({ next: { label: 'Next ▸', onClick: () => go(stepAfter(4, st.form)) } }));
    drawRule();
  }

  // ---- steps 5 and 6: one phone each ----

  // The PC address the pairing panel starts with: <tunnel address>:<daemon port>, e.g. 10.77.0.1:8779.
  function tunnelPrefill() {
    return `${hostOf(st.session.pcAddress)}:${st.report?.daemon?.port ?? DEFAULT_DAEMON_PORT}`;
  }

  async function stepPhone(role) {
    const token = st.nav;
    const label = st.form[role].label;
    const peer = st.session.peers.find((p) => p.label.toLowerCase() === label.toLowerCase());
    const stage = el('div', { class: 'remote-access-phone', 'data-phone': role });
    const isLast = stepAfter(st.step, st.form) === 7;
    const nextLabel = isLast ? 'Done ▸' : 'Next phone ▸';
    const draw = (...nodes) => paint(el('h3', {}, `${label}${peer ? ` · ${hostOf(peer.address)}` : ''}`), stage, ...nodes);

    // -- the pairing sub-state (no private key anywhere on screen) --
    async function showPairing() {
      st.held = null;
      const prefill = tunnelPrefill();
      pcAddressPref.set(prefill); // devices.js reads this key for the PC address field
      replace(stage, loading('Loading the members…'));
      let members = [];
      try { members = (await api.get('/api/principals')).filter((p) => !p.revokedAt); } catch (e) { replace(stage, errorNotice(e)); return; }
      if (token !== st.nav) return;
      const memberSelect = el('select', { 'aria-label': 'Member' },
        members.map((p) => el('option', { value: p.slug }, p.label && p.label !== p.slug ? `${p.label} (${p.slug})` : p.slug)));
      memberSelect.value = members.some((p) => p.slug === me.slug) ? me.slug : (members[0]?.slug ?? '');
      const addressInput = el('input', { type: 'text', class: 'mono', name: 'pc-address', 'aria-label': 'PC network address', value: prefill, autocomplete: 'off', spellcheck: 'false' });
      const panel = el('div', { class: 'device-pairing' });
      const message = el('div', {});
      let pairing = null;

      const drawPanel = () => {
        if (!pairing) { replace(panel); return; }
        const parsed = parseNetworkAddress(addressInput.value);
        if (parsed.error) {
          replace(panel, el('p', { class: 'field-help' }, 'Type the tunnel address the phone opens, for example 10.77.0.1:8779.'));
          return;
        }
        replace(panel,
          qrSvg(qrMatrix(pairingUrl({ ...parsed, code: pairing.code })), { label: 'QR code to pair the phone with kaarne' }),
          el('p', { class: 'field-help' }, 'Scan this with the phone\'s camera (the tunnel switched on), or open the address and type the code:'),
          el('div', { class: 'stat-value mono device-pairing-code', 'aria-label': 'Pairing code' }, pairing.code),
          el('p', {}, `Valid for ${fmtRemaining(pairing.expiresAt) ?? 'a few minutes'} (single use). Or open on the phone: `,
            el('span', { class: 'mono device-pairing-address' }, pairingAddress(parsed)), ' ', copyButton(pairingAddress(parsed), 'Copy address')));
      };
      addressInput.addEventListener('input', drawPanel);

      const pairBtn = el('button', { class: 'btn btn-primary', type: 'button' }, 'Pair this phone');
      pairBtn.addEventListener('click', async () => {
        replace(message);
        pairBtn.disabled = true;
        try {
          const res = await api.post('/api/devices/pairings', { principal: memberSelect.value });
          pairing = { code: res.code, expiresAt: res.expiresAt };
          drawPanel();
        } catch (e) { replace(message, notice('critical', friendlyMessage(e))); } finally { pairBtn.disabled = false; }
      });
      replace(stage,
        el('h4', {}, 'Pair the phone with kaarne'),
        el('p', { class: 'field-help' }, 'The phone acts as the member you pick. The code is single use and valid for a few minutes; the paired device stays signed in for 30 days.'),
        field('Member', memberSelect),
        field('PC network address', addressInput, { help: 'Prefilled with the tunnel address. It carries only an address and a code — never a key or a token.' }),
        pairBtn, message, panel);
      draw2();
    }

    function draw2() {
      draw(navBar({ next: { label: nextLabel, onClick: () => go(stepAfter(st.step, st.form)) } }));
    }

    // -- the tunnel sub-state: fetch the phone's config ONCE, draw it, drop the text --
    draw(loading('Rendering the phone config…'));
    let text;
    try { text = await api.getText(sessionUrl(`/phone/${encodeURIComponent(label)}/config`)); } catch (e) {
      if (token !== st.nav) return;
      draw(errorNotice(e), navBar());
      return;
    }
    if (token !== st.nav) { text = null; return; }
    const parsed = parseWireguardConfig(text);
    const maskedText = maskPrivateKey(text);
    const qr = qrSvg(qrMatrix(text), { label: role === 'android' ? 'WireGuard QR code for the Android app' : 'QR code of the plain WireGuard config text' });
    st.held = { nav: token, configText: text, privateKey: role === 'linux' ? parsed.privateKey : null };
    const download = el('button', {
      class: 'btn btn-small', type: 'button',
      onclick: () => { const h = heldFor(token); if (h?.configText) savePhoneConfigFile(h.configText); },
    }, `Download ${PHONE_CONFIG_FILE}`);
    text = null;
    parsed.privateKey = '';

    const warn = role === 'android'
      ? notice('critical', el('strong', {}, 'This picture contains the phone\'s private key.'), ' It is shown once, kept nowhere by kaarne, and gone when you leave this step. Do not screenshot or share it.')
      : notice('critical', el('strong', {}, 'Contains the phone\'s private key.'), ' Shown once; gone when you leave this step.');
    const proceed = el('button', { class: 'btn btn-primary', type: 'button', onclick: () => { showPairing(); } },
      role === 'android' ? 'I scanned it — continue to pairing ▸' : 'Continue to pairing ▸');

    let body;
    if (role === 'android') {
      body = [
        el('div', { class: 'remote-access-qr' }, qr),
        el('p', {}, 'On the phone: ', el('strong', {}, 'WireGuard app → ⊕ → Scan from QR code'), '. Name it kaarne, switch it on.'),
        warn,
        el('p', { class: 'field-help' }, 'What the QR encodes (the private key masked here):'),
        code(maskedText),
        el('p', { class: 'field-help' }, 'Or a file, for a phone without the WireGuard app\'s QR scanner (the same text as the QR):'),
        el('div', { class: 'actions' }, download),
      ];
    } else {
      const reveal = el('button', { class: 'btn btn-small', type: 'button' }, 'Reveal');
      const keyText = el('span', { class: 'mono remote-access-privkey' }, PRIVATE_KEY_MASK);
      let shown = false;
      reveal.addEventListener('click', () => {
        shown = !shown;
        keyText.textContent = shown && heldFor(token) ? heldFor(token).privateKey : PRIVATE_KEY_MASK;
        reveal.textContent = shown ? 'Hide' : 'Reveal';
      });
      const copyRow = (name, value) => row(name, el('span', { class: 'mono' }, value), copyButton(value, 'Copy'));
      body = [
        el('p', { class: 'field-help' }, 'Sailfish\'s VPN settings take typed values. Two ways to get them onto the phone, neither stored by kaarne:'),
        el('div', { class: 'remote-access-qr' }, qr),
        el('p', {}, el('strong', {}, 'A · Scan the text'), ' with the Camera app (Sailfish reads QR codes and offers Copy), then paste each value into the VPN fields — or ',
          el('strong', {}, 'B · type them'), ' from this screen.'),
        warn,
        copyRow('Address', parsed.address),
        row('Private key', keyText, reveal, copyButton(() => heldFor(token)?.privateKey ?? '', 'Copy'),
          el('span', { class: 'field-help' }, 'reveal to type; 44 characters')),
        copyRow('Peer public key', parsed.peerPublicKey),
        row('Endpoint', el('span', { class: 'mono' }, parsed.endpoint), copyButton(parsed.endpoint, 'Copy')),
        row('Allowed IPs', el('span', { class: 'mono' }, parsed.allowedIps)),
        row('Keepalive', el('span', { class: 'mono' }, parsed.keepalive)),
        el('p', { class: 'field-help' }, 'Sailfish OS 5.0.0 or later has WireGuard in Settings → VPN; older versions need the OpenRepos plugin.'),
        el('h4', {}, 'Or use the config file with wg-quick (a Linux phone with the kernel module and wireguard-tools)'),
        el('div', { class: 'actions' }, download),
        el('ol', { class: 'field-help' },
          el('li', {}, 'Copy kaarne-phone.conf to the phone. As root, install it under the interface name kaarne:', codeBlock('cp kaarne-phone.conf /etc/wireguard/kaarne.conf\nchmod 600 /etc/wireguard/kaarne.conf')),
          el('li', {}, 'Bring the tunnel up:', codeBlock('wg-quick up kaarne')),
          el('li', {}, 'Where systemd is present, start it at boot:', codeBlock('systemctl enable wg-quick@kaarne')),
          el('li', {}, 'Check the handshake. A handshake starts only with traffic, so send some first, then read the peer as root:', codeBlock('ping -c 3 10.77.0.1\nwg show kaarne')),
          el('li', {}, 'The peer shows "latest handshake" with a recent age and a transfer count above 0. Without it, the PC side is not reachable: check the PC\'s firewall and forwarding (step 4).'),
        ),
        el('p', { class: 'field-help' }, 'The file is the text the QR encodes, so no line differs from the Android app: no DNS line (wg-quick leaves the phone\'s resolver alone) and AllowedIPs = 10.77.0.0/24 (only the tunnel subnet goes through the tunnel). Not tested on a device yet; whether a given Sailfish build has wg-quick or the connman plugin is for you to confirm.'),
      ];
    }
    replace(stage, ...body, el('div', { class: 'actions' }, proceed));
    draw(navBar({ next: null }));
  }

  // ---- step 7: Done ----

  async function stepDone(token) {
    paint(loading('Reading the tunnel…'));
    let r = st.report;
    let devices = [];
    try { r = await api.get(REPORT_PATH, { fresh: true }); st.report = r; } catch { /* the last report */ }
    try { devices = (await api.get('/api/devices', { fresh: true })).devices ?? []; } catch { devices = []; }
    if (token !== st.nav) return;
    const peers = r?.record?.peers ?? st.session?.peers ?? [];
    const up = r?.state === 'tunnel_up' || r?.adapter?.present === true;
    const fw = r?.firewallRule?.state;
    const daemonPort = r?.daemon?.port ?? DEFAULT_DAEMON_PORT;
    const reach = daemonReachNodes(r);
    paint(
      row('Tunnel', up ? badge('good', `up · ${r?.adapter?.address ?? hostOf(st.session?.pcAddress)}`) : badge('warning', 'adapter not seen — start the kaarne tunnel in the WireGuard app')),
      row('Firewall rule', fw === 'present' ? badge('good', 'present') : badge(fw === 'absent' ? 'warning' : 'neutral', fw === 'absent' ? 'missing — go back to step 4' : (r?.firewallRule?.reason ?? 'not checked'))),
      reach.length ? row('Daemon', ...reach) : null,
      ...peers.map((p) => {
        // The report's peers[] is the source; the device rows only stand in when the report has none.
        const seen = peerSeen(p, r, devices);
        return row(p.label, el('span', { class: 'mono' }, hostOf(p.address)),
          seen.seenAt ? badge('good', `seen over the tunnel ${fmtAgo(seen.seenAt)}`) : badge('neutral', 'not seen yet'),
          seen.deviceLabel ? el('span', { class: 'field-help' }, `paired as ${seen.deviceLabel}`) : null);
      }),
      notice('info', `Test it from mobile data: turn Wi-Fi off on the phone, switch the kaarne tunnel on, and open the kaarne app (http://${hostOf(st.session?.pcAddress ?? '10.77.0.1/24')}:${daemonPort}/m.html).`),
      el('p', { class: 'field-help' }, `The handshake age itself comes from ${wgShowCommandOf(r)} in an Administrator terminal; kaarne never elevates.`),
      navBar({
        startOver: false,
        extra: [el('button', { class: 'btn', type: 'button', onclick: () => { go(7); } }, 'Check again')],
        next: { label: 'Finish', onClick: () => close() },
      }));
  }

  go(1);
  return {
    get step() { return st.step; },
    get session() { return st.session; },
    close,
    go,
  };
}

// ---- Remove ---------------------------------------------------------------------------

// The remove-plan lines (nothing elevated runs from here), the record delete, and a Revoke per phone that paired
// over the tunnel. The wizard's own PC-address default is cleared when it is still the tunnel prefill.
export function openRemove(host, { onClose = () => {} } = {}) {
  const state = { lines: [], devices: [], peers: [], subnetHost: null, done: false };
  const message = el('div', { 'aria-live': 'polite' });

  async function load() {
    replace(host, titledSection({ key: 'remote-access-remove', title: 'Remove remote access', body: loading() }));
    let report = null;
    try { report = await api.get(REPORT_PATH, { fresh: true }); } catch { report = null; }
    try { state.lines = removePlanLines(await api.get(REMOVE_PLAN_PATH, { fresh: true })); } catch { state.lines = removePlanLines(null); }
    try { state.devices = (await api.get('/api/devices', { fresh: true })).devices ?? []; } catch { state.devices = []; }
    state.peers = report?.record?.peers ?? [];
    state.subnetHost = report?.adapter?.address ? hostOf(report.adapter.address) : (state.peers[0] ? hostOf(state.peers[0].address).replace(/\.\d+$/, '.1') : null);
    draw();
  }

  async function deleteRecord(btn) {
    btn.disabled = true;
    let already = false;
    try {
      try { await api.del(RECORD_PATH); } catch (e) {
        if (e?.status !== 404) throw e;
        already = true; // 404 not_found: there is no remote-access.json, so the record is already gone
      }
      state.done = true;
      const stored = pref(PC_ADDRESS_KEY);
      if (state.subnetHost && String(stored.get() ?? '').startsWith(`${state.subnetHost}:`)) stored.set(null);
      replace(message, notice('good', already
        ? 'Kaarne has no record of the tunnel any more (already removed). Run the lines above to remove the tunnel itself.'
        : 'Kaarne\'s record of the tunnel is deleted. Run the lines above to remove the tunnel itself.'));
    } catch (e) { replace(message, notice('critical', friendlyMessage(e))); btn.disabled = false; }
  }

  function revokeRow(device) {
    const btn = el('button', { class: 'btn btn-small btn-danger', type: 'button' }, 'Revoke');
    const ctl = el('span', { class: 'ctl' }, el('span', { class: 'mono' }, device.lastRemoteAddr ?? ''), ' ', btn);
    let armed = false;
    btn.addEventListener('click', async () => {
      if (!armed) { armed = true; btn.textContent = 'Really revoke?'; return; }
      btn.disabled = true;
      try {
        await api.post(`/api/devices/${encodeURIComponent(device.deviceId)}/revoke`);
        replace(ctl, el('span', { class: 'mono' }, device.lastRemoteAddr ?? ''), ' ', badge('neutral', 'revoked'));
      } catch (e) { replace(message, notice('critical', friendlyMessage(e))); btn.disabled = false; armed = false; btn.textContent = 'Revoke'; }
    });
    return el('div', { class: 'row st-row', 'data-device': device.deviceId }, el('span', { class: 'lbl' }, device.label), ctl);
  }

  function draw() {
    const deleteBtn = el('button', { class: 'btn btn-danger', type: 'button' }, 'Delete kaarne\'s record');
    deleteBtn.addEventListener('click', () => { deleteRecord(deleteBtn); });
    const paired = state.peers.map((p) => deviceForPeer(p, state.devices)).filter(Boolean);
    replace(host, titledSection({
      key: 'remote-access-remove', title: 'Remove remote access',
      body: el('div', { class: 'remote-access-remove' },
        el('p', { class: 'field-help' }, 'Kaarne never runs these: open an Administrator terminal and paste them. They remove the WireGuard tunnel service and the firewall rule.'),
        code(state.lines.join('\n')),
        el('div', { class: 'actions' }, copyButton(state.lines.join('\n'), 'Copy')),
        el('h3', {}, 'Phones paired over the tunnel'),
        paired.length ? el('div', {}, paired.map(revokeRow))
          : el('p', { class: 'field-help' }, 'No active device was last seen at a tunnel address.'),
        el('p', { class: 'field-help' }, 'Revoking stops that phone\'s sign-in at once; the WireGuard peer disappears with the tunnel.'),
        message,
        el('div', { class: 'actions' }, deleteBtn,
          el('button', { class: 'btn', type: 'button', onclick: () => { replace(host); onClose(); } }, state.done ? 'Close' : 'Cancel'))),
    }));
  }

  load();
  return { close: () => { replace(host); onClose(); } };
}
