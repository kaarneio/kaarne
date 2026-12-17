// SPDX-License-Identifier: AGPL-3.0-or-later
// The Settings page's Instance-tier
// "Gate & build" panel. Admin only: settings/index.js
// mounts it for admins and nobody else.
//
// Sections: each is a sub-panel (settings/subPanel.js — the kit's panelHost) inside
// the form: a header bar above (chevron toggle, title, hint, Save) and one titleless card of rows in the body. The header
// is the only collapse toggle; the fold is remembered per browser by the panel layout ('kaarne.settings.sub.<key>…').
//
//   Running-session caps — maxRunningSessions / maxChildrenPerParent (kaarne_meta instance.*),
//                          GET/PUT /api/instance/session-caps, 1..128; moved here from the Harnesses panel.
//   Auto-resume          — the six settings of the daemon's resume of a
//                          session whose turn died on a model API error (on/off, the minutes between attempts, which
//                          roles, the per-session daily cap, what a usage cap does, when children are told);
//                          GET/PUT /api/instance/auto-resume (admin write); the pass re-reads them at every pass.
//   Build & gate         — the config.json build knobs (rows 3–10): test / build / web-test concurrency per repo, the
//                          machine-wide gate slots, max worktrees per repo, the build disk budget, the build census'
//                          refresh interval and "pause during gate"; GET/PUT /api/instance/build-settings (admin).
//                          An env-sourced value is read-only with the variable's NAME as a warning badge; a save sends
//                          only the fields that changed.
//
//   Postgres test root   — test_pg_root, the Postgres installation root a build storage="postgres" job runs against
//                          GET/PUT /api/instance/test-pg-root (admin; "" clears; the server refuses a
//                          relative path, a control character or an over-long value).
//
// The SERVER is the judge: every form is novalidate (the browser's own min/max never pre-empts a save), and a refusal
// (400 "maxRunningSessions must be between 1 and 128.") lands INLINE under the field it is about — the server's own
// words — with the typed value kept for correction (reaping.js's pattern). Which field: the error's own `field`, else
// the JSON key the message starts with.

import { api, friendlyMessage } from '../../api.js';
import { el, replace, notice, badge } from '../../dom.js';
import { field, fieldError } from '../../ui/form.js';
import { notify } from '../../ui/notices.js'; // UX-NOTICES
import { formSection } from './subPanel.js'; // Header bar above, one titleless card in the body

export const SESSION_CAPS_PATH = '/api/instance/session-caps';
export const BUILD_SETTINGS_PATH = '/api/instance/build-settings';
export const TEST_PG_ROOT_PATH = '/api/instance/test-pg-root';
export const AUTO_RESUME_PATH = '/api/instance/auto-resume';
export const GIB = 1024 ** 3;

/** Which of `keys` a refusal is about: the error's own `field`, else the key its message starts with. */
export function refusedKey(e, keys) {
  if (e?.field && keys.includes(e.field)) return e.field;
  const message = String(e?.message ?? '');
  let best = null;
  for (const key of keys) {
    if (message.startsWith(`${key} `) && (!best || key.length > best.length)) best = key;
  }
  return best;
}

/** "caps 16 / 8" — the caps part of the panel summary. */
export function capsSummary(caps) {
  if (!caps) return 'caps unavailable';
  return `caps ${caps.maxRunningSessions ?? '?'} / ${caps.maxChildrenPerParent ?? '?'}`;
}

/** "tests 1 · builds 2 · gate slots 4" — the build part of the panel summary ('' when the route is unavailable). */
export function buildSummary(settings) {
  if (!settings) return '';
  const v = (key) => settings[key]?.value ?? '?';
  return `tests ${v('testConcurrency')} · builds ${v('buildConcurrency')} · gate slots ${v('gateSlots')}`;
}

/** Bytes -> the GiB the budget field shows ("40", "1.5"). */
export function gibText(bytes) {
  const gib = Number(bytes) / GIB;
  if (!Number.isFinite(gib)) return '';
  return Number.isInteger(gib) ? String(gib) : gib.toFixed(2).replace(/\.?0+$/, '');
}

// ---- Running-session caps -------------------------------------------------------------------------------------

const CAP_ROWS = [
  { key: 'maxRunningSessions', label: 'Max running sessions (instance)',
    help: 'A launch or fanout that would take the instance past this many running sessions is refused. Default 16.' },
  { key: 'maxChildrenPerParent', label: 'Max running children per lead',
    help: 'Running children one lead may have at once; exited children do not count. Default 8.' },
];

/**
 * The "Running-session caps" card for a GET /api/instance/session-caps answer. `onSaved(next)` runs after an
 * accepted save with the server's answer (the caller redraws).
 */
export function sessionCapsCard(caps, { onSaved = null } = {}) {
  const inputs = {};
  const fields = {};
  const rows = CAP_ROWS.map((row) => {
    const input = el('input', {
      type: 'number', name: row.key, step: '1', min: String(caps.min), max: String(caps.max), value: String(caps[row.key]),
    });
    inputs[row.key] = input;
    fields[row.key] = field(row.label, input, { help: `${row.help} Range ${caps.min}–${caps.max}.` });
    return el('div', { class: 'row gate-setting-row', 'data-setting': row.key }, fields[row.key]);
  });
  const message = el('div', { class: 'gate-message' });
  const save = el('button', { class: 'btn btn-primary', type: 'submit' }, 'Save caps');
  const { form } = formSection({
    key: 'gate-caps', title: 'Running-session caps', summary: 're-read at every launch', save, formClass: 'session-caps',
    children: [el('div', { class: 'rows st-rows' }, rows), message],
  });

  form.addEventListener('submit', async (ev) => {
    ev.preventDefault();
    save.disabled = true;
    replace(message);
    for (const node of Object.values(fields)) fieldError(node, null);
    // Both fields, as typed: an empty or fractional value goes to the server and is refused there, in its words.
    const body = {};
    for (const row of CAP_ROWS) {
      const raw = inputs[row.key].value;
      body[row.key] = raw === '' ? null : Number(raw);
    }
    try {
      const next = await api.put(SESSION_CAPS_PATH, body);
      notify('Session caps saved.', { variant: 'success', id: 'settings-save' }); // UX-NOTICES
      await onSaved?.(next);
    } catch (e) {
      const key = refusedKey(e, CAP_ROWS.map((r) => r.key));
      if (key) fieldError(fields[key], friendlyMessage(e));
      else replace(message, notice('critical', friendlyMessage(e)));
      notify(friendlyMessage(e), { variant: 'error' }); // UX-NOTICES
      save.disabled = false;
    }
  });
  return form;
}

// ---- Auto-resume after a model API error ----------------------

// One row per setting: `key` is the route's JSON key, `setting` the name the server's refusals start with (that is how a
// refusal finds its row: refusedKey()).
export const AUTO_RESUME_ROWS = [
  { key: 'enabled', setting: 'auto_resume_enabled', kind: 'toggle', label: 'Resume a session after a model API error',
    help: 'When a turn ends because the model API failed (overloaded, a server error, a network drop), the daemon sends the session a resume turn after the delays below, then gives up and tells you. ' +
      'Turning it off cancels every resume that is already scheduled. On by default.' },
  { key: 'delaysMinutes', setting: 'auto_resume_delays_minutes', kind: 'text', label: 'Minutes between attempts', placeholder: '5,10,15',
    help: 'Comma-separated whole minutes, counted from the moment the harness itself gives up. The number of items is the number of attempts: "5,10,15" resumes after 5, then 10 more, then 15 more minutes, and gives up after the third. Default 5,10,15.' },
  { key: 'roles', setting: 'auto_resume_roles', kind: 'select', label: 'Which sessions',
    options: [['all', 'Every role'], ['leads', 'Leads only (Chief and Overseer)']],
    help: 'Workers stall the same way leads do, so the default is every role. The built-in Ask AI card never auto-resumes.' },
  { key: 'maxPerSessionPerDay', setting: 'auto_resume_max_per_session_per_day', kind: 'number', label: 'Most resumes per session per day',
    help: 'A guard against a session that keeps failing and recovering. Default 6.' },
  { key: 'usageCap', setting: 'auto_resume_usage_cap', kind: 'select', label: 'When a usage cap is reached',
    options: [['resume_at_reset', 'Tell me, then resume once at the reset time'], ['notify_only', 'Tell me only; I resume']],
    help: 'A usage limit lasts hours, so it is never retried every few minutes. With the first choice the daemon resumes once at the reset time the error gives (or an hour later); after that it counts as a failure. Default: resume at the reset.' },
  { key: 'childrenNotice', setting: 'auto_resume_children_notice', kind: 'select', label: 'Tell the children of a lead that is down',
    options: [['on_gave_up', 'When the lead is dropped'], ['on_first_error', 'At the first error'], ['never', 'Never']],
    help: 'A direct child gets one short message, so it can finish its step and wait instead of working on. Each message costs the child a turn, so the default is only when the lead has been given up on.' },
];
export const AUTO_RESUME_SETTINGS = AUTO_RESUME_ROWS.map((r) => r.setting);

/** "5,10,15 min · all roles" / "off" — the card header's state text. */
export function autoResumeSummary(settings) {
  if (!settings) return '';
  if (!settings.enabled) return 'off';
  return `${settings.delaysMinutes} min · ${settings.roles === 'leads' ? 'leads only' : 'all roles'}`;
}

function autoResumeControl(row, settings) {
  const value = settings[row.key];
  if (row.kind === 'toggle') {
    const box = el('input', { type: 'checkbox', name: row.key });
    box.checked = value === true;
    return box;
  }
  if (row.kind === 'select') {
    const select = el('select', { name: row.key }, row.options.map(([v, text]) => el('option', { value: v, selected: value === v }, text)));
    select.value = value; // after the options exist, so the browser can select it
    return select;
  }
  if (row.kind === 'number') {
    return el('input', {
      type: 'number', name: row.key, step: '1', value: String(value),
      min: String(settings.limits?.perDayMin ?? 1), max: String(settings.limits?.perDayMax ?? 100),
    });
  }
  return el('input', { type: 'text', name: row.key, value: String(value), placeholder: row.placeholder ?? '', spellcheck: 'false' });
}

/** What a control holds, as the route takes it — as typed (the server judges); an empty number field goes as null. */
export function readAutoResumeControl(row, control) {
  if (row.kind === 'toggle') return control.checked === true;
  if (row.kind === 'number') return control.value === '' ? null : Number(control.value);
  return control.value;
}

/**
 * The "Auto-resume" card for a GET /api/instance/auto-resume answer. A save sends every field as typed; a refusal
 * (400 `auto_resume_delays_minutes item "abc" is not a whole number …`) lands inline under the field it names, the
 * typed value kept and nothing stored. `onSaved(next)` runs after an accepted save with the server's answer.
 */
export function autoResumeCard(settings, { onSaved = null } = {}) {
  const controls = {};
  const fields = {};
  const rows = AUTO_RESUME_ROWS.map((row) => {
    const control = autoResumeControl(row, settings);
    controls[row.key] = control;
    let node;
    if (row.kind === 'toggle') {
      node = el('div', { class: 'field gate-toggle' },
        el('div', { class: 'st-add gate-control' }, el('label', { class: 'check' }, control, row.label)),
        el('p', { class: 'field-help' }, row.help));
    } else {
      node = field(row.label, control, { help: row.help });
    }
    fields[row.key] = node;
    return el('div', { class: 'row gate-setting-row', 'data-setting': row.key }, node);
  });
  const message = el('div', { class: 'gate-message' });
  const save = el('button', { class: 'btn btn-primary', type: 'submit' }, 'Save auto-resume');
  const { form } = formSection({
    key: 'gate-autoresume', title: 'Auto-resume after an API error', summary: `re-read at every pass · ${autoResumeSummary(settings)}`, save, formClass: 'auto-resume',
    children: [el('div', { class: 'rows st-rows' }, rows), message],
  });

  form.addEventListener('submit', async (ev) => {
    ev.preventDefault();
    save.disabled = true;
    replace(message);
    for (const node of Object.values(fields)) fieldError(node, null);
    const body = {};
    for (const row of AUTO_RESUME_ROWS) body[row.key] = readAutoResumeControl(row, controls[row.key]);
    try {
      const next = await api.put(AUTO_RESUME_PATH, body);
      const cancelled = Number(next?.cancelledScheduled ?? 0);
      notify(cancelled > 0 ? `Auto-resume saved; ${cancelled} scheduled resume${cancelled === 1 ? '' : 's'} cancelled.` : 'Auto-resume saved.',
        { variant: 'success', id: 'settings-save' }); // UX-NOTICES
      await onSaved?.(next);
    } catch (e) {
      const row = AUTO_RESUME_ROWS.find((r) => r.setting === refusedKey(e, AUTO_RESUME_SETTINGS));
      if (row) fieldError(fields[row.key], friendlyMessage(e));
      else replace(message, notice('critical', friendlyMessage(e)));
      notify(friendlyMessage(e), { variant: 'error' }); // UX-NOTICES
      save.disabled = false;
    }
  });
  return form;
}

// ---- Build & gate (rows 3–10) -------------------------------------------------------------------------------------

export const BUILD_GROUPS = [
  {
    id: 'concurrency',
    title: 'Concurrency',
    hint: 'how many jobs run at once — the rest wait in line',
    rows: [
      { key: 'testConcurrency', label: 'Full test suites at once (per repo)',
        help: 'build action=test jobs for the same repo that may run together; the rest queue first come, first served. Default 1.' },
      { key: 'buildConcurrency', label: 'Builds at once (per repo)',
        help: 'configure / build / all jobs for the same repo; tests never wait behind builds. Default 2.' },
      { key: 'webTestConcurrency', label: 'Web test runs at once (per repo)',
        help: 'build action=webtest jobs; they take no gate lock, so this is their only bound. Default 2.' },
      { key: 'gateSlots', label: 'Gate slots (machine-wide)',
        help: 'How many test jobs on this machine may run their concurrent-safe phase together; the exclusive phase still takes the one gate lock. Default 4.' },
    ],
  },
  {
    id: 'disk',
    title: 'Worktrees & disk',
    hint: 'what a launch may take',
    rows: [
      { key: 'maxWorktreesPerRepo', label: 'Max worktrees per repo',
        help: 'A launch that needs a worktree is refused once its repo has this many. 0 = no limit. Default 8.' },
      { key: 'buildBudgetBytes', kind: 'gib', label: 'Build disk budget (GiB)', step: 'any',
        help: 'How much the build root may hold before automatic build reaping (Reaping → Builds: auto) evicts the coldest build dirs. 1 GiB to 64 TiB. Default 40 GiB.' },
    ],
  },
  {
    id: 'census',
    title: 'Build census',
    hint: 'the background walk that sizes every build dir',
    rows: [
      { key: 'censusIntervalSeconds', label: 'Refresh every (seconds)',
        help: 'How often the build root is re-measured. 30 seconds to one day; a change applies after the current wait. Default 300.' },
      { key: 'censusPauseDuringGate', kind: 'toggle', label: 'Pause the census while the gate runs',
        help: 'On (the default): the walk never competes with a full test run for the disk.' },
    ],
  },
];
export const BUILD_KEYS = BUILD_GROUPS.flatMap((g) => g.rows.map((r) => r.key));

function sourceBadge(setting) {
  if (setting.source === 'env') return badge('warning', `env · ${setting.envVar}`);
  if (setting.source === 'config') return badge('info', 'config');
  return badge('neutral', 'default');
}

function buildControl(row, setting) {
  const disabled = setting.readOnly === true;
  if (row.kind === 'toggle') {
    const box = el('input', { type: 'checkbox', name: row.key, disabled });
    box.checked = setting.value === true;
    return box;
  }
  const gib = row.kind === 'gib';
  return el('input', {
    type: 'number', name: row.key, step: row.step ?? '1', disabled,
    min: setting.min != null ? (gib ? gibText(setting.min) : String(setting.min)) : null,
    max: setting.max != null ? (gib ? gibText(setting.max) : String(setting.max)) : null,
    value: gib ? gibText(setting.value) : String(setting.value),
  });
}

/** The value a control holds, in the route's units (bytes for the budget); null for an empty number field. */
export function readBuildControl(row, control) {
  if (row.kind === 'toggle') return control.checked === true;
  if (control.value === '') return null;
  const n = Number(control.value);
  return row.kind === 'gib' ? Math.round(n * GIB) : n;
}

/**
 * The "Build & gate" card for a GET /api/instance/build-settings answer. A save sends only what changed (an untouched
 * value — even one outside the route's range, e.g. a hand-edited config.json — is never re-sent and refused);
 * `onSaved(next)` runs after an accepted save.
 */
export function buildSettingsCard(settings, { onSaved = null } = {}) {
  const controls = {};
  const fields = {};
  // A row the server does not send (an older build) is simply not drawn — nor sent.
  const shown = BUILD_GROUPS.map((g) => ({ ...g, rows: g.rows.filter((r) => settings[r.key]) })).filter((g) => g.rows.length);
  const groups = shown.map((group) => el('section', { class: 'st-section gate-group', 'data-group': group.id },
    el('h3', { class: 'st-section-title' }, group.title, el('span', { class: 'hint' }, group.hint)),
    el('div', { class: 'rows st-rows' }, group.rows.map((row) => {
      const setting = settings[row.key];
      const control = buildControl(row, setting);
      controls[row.key] = control;
      const help = setting.readOnly ? `Set by the ${setting.envVar} environment variable — read-only here. ${row.help}` : row.help;
      let node;
      if (row.kind === 'toggle') {
        node = el('div', { class: 'field gate-toggle' },
          el('div', { class: 'st-add gate-control' }, el('label', { class: 'check' }, control, row.label), sourceBadge(setting)),
          el('p', { class: 'field-help' }, help));
      } else {
        node = field(row.label, el('div', { class: 'st-add gate-control' }, control, sourceBadge(setting)), { help });
      }
      fields[row.key] = node;
      return el('div', { class: 'row gate-setting-row', 'data-setting': row.key }, node);
    }))));
  const editable = shown.flatMap((g) => g.rows).filter((row) => settings[row.key].readOnly !== true);
  const message = el('div', { class: 'gate-message' });
  const save = el('button', { class: 'btn btn-primary', type: 'submit' }, 'Save');
  if (!editable.length) save.disabled = true;
  const { form } = formSection({
    key: 'gate-build', title: 'Build & gate', summary: 'config.json — an env value wins over a saved one', save, formClass: 'build-settings',
    children: [groups, message],
  });

  form.addEventListener('submit', async (ev) => {
    ev.preventDefault();
    save.disabled = true;
    replace(message);
    for (const node of Object.values(fields)) fieldError(node, null);
    const body = {};
    for (const row of editable) {
      const value = readBuildControl(row, controls[row.key]);
      const before = row.kind === 'gib' ? Math.round(Number(gibText(settings[row.key].value)) * GIB) : settings[row.key].value;
      if (value !== before) body[row.key] = value;
    }
    try {
      const next = await api.put(BUILD_SETTINGS_PATH, body);
      notify('Build settings saved.', { variant: 'success', id: 'settings-save' }); // UX-NOTICES
      await onSaved?.(next);
    } catch (e) {
      const key = refusedKey(e, BUILD_KEYS);
      if (key && fields[key]) fieldError(fields[key], friendlyMessage(e));
      else replace(message, notice('critical', friendlyMessage(e)));
      notify(friendlyMessage(e), { variant: 'error' }); // UX-NOTICES
      save.disabled = false;
    }
  });
  return form;
}

// ---- Postgres test root -----------------------------------------------------

/**
 * The "Postgres test root" card for a GET /api/instance/test-pg-root answer ({ testPgRoot }). The Postgres installation
 * root (bin/ + include/) a `build storage="postgres"` job runs against; the build tool re-reads it for every job. A save
 * sends the field as typed — "" clears it — and a refusal (relative path, control character, over-long value) lands
 * inline under the field in the server's own words, the typed value kept and nothing stored. `onSaved(next)` runs after
 * an accepted save.
 */
export function testPgRootCard(answer, { onSaved = null } = {}) {
  const input = el('input', { type: 'text', name: 'testPgRoot', value: String(answer?.testPgRoot ?? ''), placeholder: 'D:/postgres/18', spellcheck: 'false' });
  const fieldNode = field('Postgres installation root (test_pg_root)', input, {
    help: 'The absolute path of a Postgres installation (the folder holding bin/ and include/) that `build storage="postgres"` jobs run against. ' +
      'Read again for every job, so a save applies to the next one. Leave empty to clear it.',
  });
  const message = el('div', { class: 'gate-message' });
  const save = el('button', { class: 'btn btn-primary', type: 'submit' }, 'Save');
  const { form } = formSection({
    key: 'gate-pgroot', title: 'Postgres test root', summary: 're-read at every build job', save, formClass: 'test-pg-root',
    children: [el('div', { class: 'rows st-rows' }, el('div', { class: 'row gate-setting-row', 'data-setting': 'testPgRoot' }, fieldNode)), message],
  });

  form.addEventListener('submit', async (ev) => {
    ev.preventDefault();
    save.disabled = true;
    replace(message);
    fieldError(fieldNode, null);
    try {
      const next = await api.put(TEST_PG_ROOT_PATH, { testPgRoot: input.value });
      notify('Postgres test root saved.', { variant: 'success', id: 'settings-save' }); // UX-NOTICES
      await onSaved?.(next);
    } catch (e) {
      fieldError(fieldNode, friendlyMessage(e)); // the one field: every refusal is about it
      notify(friendlyMessage(e), { variant: 'error' }); // UX-NOTICES
      save.disabled = false;
    }
  });
  return form;
}

// ---- the panel ----------------------------------------------------------------------------------------------------

/**
 * renderGateBuild(container, { onSummary }) — the Gate & build panel body. A route that fails costs only its own card
 * (a notice in its place, never a silent "no card").
 */
export async function renderGateBuild(container, { onSummary = null } = {}) {
  const read = (path) => api.get(path, { fresh: true }).then((value) => ({ value, error: null }), (e) => ({ value: null, error: friendlyMessage(e) }));
  const [caps, autoResume, build, pgRoot] =
    await Promise.all([read(SESSION_CAPS_PATH), read(AUTO_RESUME_PATH), read(BUILD_SETTINGS_PATH), read(TEST_PG_ROOT_PATH)]);
  onSummary?.([capsSummary(caps.value), buildSummary(build.value)].filter(Boolean).join(' · '));
  const redraw = () => renderGateBuild(container, { onSummary });
  replace(container,
    el('p', { class: 'field-help' },
      'How much runs at once on this instance. The daemon re-reads every value here at the next launch or job — no restart. ' +
      'The same values are set from the command line with `kaarne --set-test-concurrency N`, `--set-build-concurrency N`, ' +
      '`--set-max-worktrees N`, `--set-build-budget 40G` and `--set-census-interval S`.'),
    caps.value ? sessionCapsCard(caps.value, { onSaved: redraw }) : notice('critical', `Running-session caps: ${caps.error}`),
    autoResume.value ? autoResumeCard(autoResume.value, { onSaved: redraw }) : notice('critical', `Auto-resume: ${autoResume.error}`),
    build.value ? buildSettingsCard(build.value, { onSaved: redraw }) : notice('critical', `Build & gate: ${build.error}`),
    pgRoot.value ? testPgRootCard(pgRoot.value, { onSaved: redraw }) : notice('critical', `Postgres test root: ${pgRoot.error}`));
}
