// SPDX-License-Identifier: AGPL-3.0-or-later
// The PURE half of the two sections of #/configure, "Setup checks" and "Who may do what" (and ?state=calm).
// No DOM, no request: every function takes what the hub has read and answers what the section draws.
//
//   Setup checks      seven checks, each one line: state (red, look, green), what is checked, what was found, the one page that fixes
//                     it. Each is a function of what was read. A read that failed or was refused is `null` (or absent) and the check
//                     answers state 'look' with notRead: true — never green. A check that has nothing to compare is not "fine" either.
//   Who may do what   the people table (person, standing, one cell per workspace) and the agent-roles table (what each role may
//                     do, and how many of it run). Read-only: these functions only describe cells; nothing here writes.
//
// The seven rules can be cut or reworded; a wrong rule is a red line nobody trusts. Where a
// rule is left open, the choice is named on the check below.

const num = (n) => Number(n).toLocaleString('en-US');
const plural = (n, one, many) => `${num(n)} ${n === 1 ? one : many}`;
const names = (list, max = 4) => (list.length > max ? `${list.slice(0, max).join(', ')} and ${num(list.length - max)} more` : list.join(', '));

export const CHECK_STATES = ['red', 'look', 'green'];
// the one page that fixes a check: { label, href, admin } — `admin` true: the page is an administrator's, a member is not sent there
const ACT = {
  freshness: { label: 'Freshness', href: '#/freshness', admin: false },
  members: { label: 'Members', href: '#/members', admin: true },
  settings: { label: 'Settings', href: '#/settings', admin: true },
  wsSettings: (slug) => ({ label: 'Workspace settings', href: `#/settings/workspace/${encodeURIComponent(slug)}`, admin: true }),
};

const make = (id, what, state, found, act = null, notRead = false) => ({ id, what, state, notRead, found, act });
const unread = (id, what, why, act = null) => make(id, what, 'look', `Not read: ${why}.`, act, true);

// ---- 1. every indexed file is fresh ---------------------------------------------------------------------------------------------

// The index never stores a path that has a dot-prefixed component (the hard dotfile rule: ".obsidian/app.json", "docs/.cache/x"). A file
// stored before the rule stays tracked and reads "changed" for good, and a re-index skips it again. Only the dot rule is mirrored here;
// the denylist of secret file names is not (GET /api/repos/:id/files lists the tracked paths, not why one is refused).
export const isRefusedPath = (path) => typeof path === 'string' && path.split(/[\\/]/).some((part) => part.length > 1 && part.startsWith('.') && part !== '..');

// How many of a repo's tracked paths are refused by rule, from the pages of GET /api/repos/:id/files: [{ total, paths }].
export const refusedTracked = (pages) => (Array.isArray(pages) ? pages : []).reduce((n, p) => n + (Array.isArray(p?.paths) ? p.paths.filter(isRefusedPath).length : 0), 0);

// checkFresh({ scope, freshness, refused })
//   freshness  GET /api/freshness?workspace=<scope> (null: not read)
//   refused    { [repoId]: { refused: n } | { skipped: 'text' } | { error: 'text' } } for each repo that read "changed": n tracked paths refused by rule
// A changed file under a refused path is LEFT OUT and does not keep the check red; the line says how many.
// The list of changed files is not served — only counts — so the files left out of a repo are min(changed, its tracked refused paths): the
// page cannot prove which tracked files changed, and says so in the line. A repo whose tracked paths could not be listed is not guessed.
export function checkFresh({ scope = null, freshness = null, refused = {} } = {}) {
  const what = 'Every indexed file is fresh';
  if (!scope) return unread('fresh', what, 'no workspace is in scope', ACT.freshness);
  if (!freshness || !Array.isArray(freshness.repos)) return unread('fresh', what, `the freshness of ${scope} could not be read`, ACT.freshness);
  let counted = 0;
  let leftOut = 0;
  const wrong = [];
  const leftIn = [];
  const failed = [];
  const skipped = [];
  for (const r of freshness.repos) {
    const changed = r.changedCount ?? 0;
    const missing = r.missingCount ?? 0;
    const name = r.repo ?? String(r.repoId);
    let out = 0;
    if (changed > 0) {
      const info = refused?.[r.repoId];
      if (info && Number.isInteger(info.refused)) out = Math.min(changed, info.refused);
      else if (info?.skipped) skipped.push(`${name} (${info.skipped})`);
      else { failed.push(name); continue; } // its files could not be listed: its changed files are neither counted nor left out
    }
    if (out > 0) leftIn.push(`${name} ${num(out)}`);
    leftOut += out;
    const rest = changed - out + missing;
    counted += rest;
    if (rest > 0) wrong.push(`${name} ${num(rest)}`);
  }
  const outText = leftOut ? ` ${plural(leftOut, 'file', 'files')} left out: under dot-prefixed paths the index refuses (${leftIn.join(', ')}); a re-index skips them again, and the list of changed files is not served, so the page counts the tracked refused paths.` : '';
  if (failed.length && !counted) return unread('fresh', what, `the tracked files of ${names(failed)} could not be listed, so a changed file cannot be told from a refused one`, ACT.freshness);
  const skipText = skipped.length ? ` Not checked for refused paths: ${skipped.join(', ')}.` : '';
  if (counted > 0) {
    const failText = failed.length ? ` Not read: the tracked files of ${names(failed)} could not be listed.` : '';
    return make('fresh', what, 'red', `${plural(counted, 'file', 'files')} changed or missing on disk: ${names(wrong)}.${outText}${skipText}${failText}`, ACT.freshness);
  }
  return make('fresh', what, 'green', `${plural(freshness.repos.length, 'repo', 'repos')} read, no file changed or missing on disk.${outText}${skipText}`, ACT.freshness);
}

// ---- 2. a second administrator exists -------------------------------------------------------------------------------------------

// checkSecondAdmin({ principals }) — GET /api/principals. One admin is "look": the last admin cannot be demoted or revoked, and nobody
// else can make a token if that one is lost. None is red.
export function checkSecondAdmin({ principals = null } = {}) {
  const what = 'A second administrator exists';
  if (!Array.isArray(principals)) return unread('admin', what, 'the members could not be read', ACT.members);
  const admins = principals.filter((p) => !p?.revokedAt && p?.isAdmin === true).map((p) => p.label || p.slug);
  if (!admins.length) return make('admin', what, 'red', 'No administrator was read. Nobody can create a member or a token.', ACT.members);
  if (admins.length === 1) {
    return make('admin', what, 'look', `1 admin read (${admins[0]}). The last admin cannot be demoted or revoked, and nobody else can make a token if that one is lost.`, ACT.members);
  }
  return make('admin', what, 'green', `${num(admins.length)} admins: ${names(admins)}.`, ACT.members);
}

// ---- 3. every role has a default variant an agent may launch ---------------------------------------------------------------------

const usable = (v) => v?.enabled !== false && v?.available !== false && !(Array.isArray(v?.unavailableReasons) && v.unavailableReasons.length);
const roleName = (p) => p?.displayName || p?.policyKey || '?';

// checkDefaultVariants({ scope, policies }) — GET /api/workspaces/:slug/role-policies. A role fails when it has no default variant, or
// its default is disabled or unavailable (the server's own reasons). Metered defaults are the next check's.
export function checkDefaultVariants({ scope = null, policies = null } = {}) {
  const what = 'Every role has a default variant an agent may launch';
  const act = scope ? ACT.wsSettings(scope) : null;
  if (!scope) return unread('defaults', what, 'no workspace is in scope');
  if (!Array.isArray(policies)) return unread('defaults', what, `the role policies of ${scope} could not be read`, act);
  if (!policies.length) return make('defaults', what, 'look', `${scope} has no role policy yet.`, act);
  const bad = [];
  for (const p of policies) {
    const variants = Array.isArray(p?.variants) ? p.variants : [];
    const def = variants.find((v) => v?.isDefault === true);
    if (!def) bad.push(`${roleName(p)}: no default variant`);
    else if (!usable(def)) bad.push(`${roleName(p)}: ${def.variantKey ?? 'the default'} is ${def.enabled === false ? 'disabled' : 'unavailable'}`);
  }
  if (bad.length) return make('defaults', what, 'red', `${num(policies.length - bad.length)} of ${num(policies.length)}. ${bad.join('; ')}.`, act);
  return make('defaults', what, 'green', `${num(policies.length)} of ${num(policies.length)}: every default is enabled and available.`, act);
}

// ---- 4. metered variants are fenced --------------------------------------------------------------------------------------------

// checkMeteredFenced({ scope, policies }) — a metered (API-billed) variant is launched only by a role that holds "may launch metered",
// and never as a default. Red: a metered variant is some role's default (a launch with no pick would bill the API). Green otherwise.
export function checkMeteredFenced({ scope = null, policies = null } = {}) {
  const what = 'Metered variants are fenced';
  const act = scope ? ACT.wsSettings(scope) : null;
  if (!scope) return unread('metered', what, 'no workspace is in scope');
  if (!Array.isArray(policies)) return unread('metered', what, `the role policies of ${scope} could not be read`, act);
  const metered = [];
  const asDefault = [];
  for (const p of policies) {
    for (const v of Array.isArray(p?.variants) ? p.variants : []) {
      if (v?.metered !== true) continue;
      metered.push(`${roleName(p)} · ${v.variantKey}`);
      if (v.isDefault === true) asDefault.push(`${roleName(p)} · ${v.variantKey}`);
    }
  }
  const holders = policies.filter((p) => p?.capabilities?.launchMetered === true).map(roleName);
  if (asDefault.length) return make('metered', what, 'red', `${names(asDefault)} ${asDefault.length === 1 ? 'is a role\'s default' : 'are defaults'} and API-billed: a launch with no pick bills the API.`, act);
  if (!metered.length) return make('metered', what, 'green', 'No API-billed variant exists.', act);
  const who = holders.length ? `only ${names(holders)} ${holders.length === 1 ? 'holds' : 'hold'} "may launch metered"` : 'no role holds "may launch metered"';
  return make('metered', what, 'green', `${plural(metered.length, 'API-billed variant', 'API-billed variants')} (${names(metered)}); ${who}; none is a default.`, act);
}

// ---- 5. running sessions are under the cap ---------------------------------------------------------------------------------------

// checkSessionCap({ isAdmin, sessions, caps }) — sessions: GET /api/agent-sessions?workspace=all&status=running (an array); caps: GET
// /api/instance/session-caps. The count is the instance's only for an administrator: a member's list holds the sessions of the
// workspaces they belong to. Red: at or over the cap. Look: from 80 percent.
export function checkSessionCap({ isAdmin = false, sessions = null, caps = null } = {}) {
  const what = 'Running sessions are under the cap';
  if (!Array.isArray(sessions)) return unread('cap', what, 'the running sessions could not be read', ACT.settings);
  if (!caps || !Number.isInteger(caps.maxRunningSessions)) return unread('cap', what, 'the session caps could not be read', ACT.settings);
  if (!isAdmin) return unread('cap', what, 'a member reads only the sessions of their own workspaces, so the instance count is not known', ACT.settings);
  const running = sessions.filter((s) => !s?.status || s.status === 'running').length;
  const cap = caps.maxRunningSessions;
  const lead = Number.isInteger(caps.maxChildrenPerParent) ? ` a lead may hold ${num(caps.maxChildrenPerParent)} children.` : '';
  const text = `${num(running)} of ${num(cap)} running;${lead}`.replace(/;$/, '.');
  const state = running >= cap ? 'red' : running >= cap * 0.8 ? 'look' : 'green';
  return make('cap', what, state, state === 'red' ? `${text} Nothing more can launch.` : text, ACT.settings);
}

// ---- 6. every workspace an agent works in has a role set ------------------------------------------------------------------------

// checkWorkspaceRoles({ rows, policiesBy }) — rows: the hub's workspace rows (configureRows: state, running); policiesBy: { slug: policies
// | null } for every workspace where something runs (null: that read failed). Red: a workspace where a session runs has no role policy.
// A workspace whose summary was not read may be running something: the check is then not read unless it is already red.
export function checkWorkspaceRoles({ rows = [], policiesBy = {} } = {}) {
  const what = 'Every workspace an agent works in has a role set';
  const busy = rows.filter((r) => r.state !== 'unknown' && r.running > 0);
  const blind = rows.filter((r) => r.state === 'unknown').map((r) => r.slug);
  const bare = busy.filter((r) => Array.isArray(policiesBy[r.slug]) && !policiesBy[r.slug].length);
  const lost = busy.filter((r) => !Array.isArray(policiesBy[r.slug])).map((r) => r.slug);
  if (bare.length) {
    const extra = [lost.length ? `Not read: ${names(lost)}.` : null, blind.length ? `No summary: ${names(blind)}.` : null].filter(Boolean).join(' ');
    return make('roles', what, 'red', `${names(bare.map((r) => `${r.slug} (${plural(r.running, 'session', 'sessions')})`))} ${bare.length === 1 ? 'runs' : 'run'} agents with no role policy. ${extra}`.trim(),
      ACT.wsSettings(bare[0].slug));
  }
  if (lost.length || blind.length) {
    const why = [lost.length ? `the role policies of ${names(lost)} could not be read` : null, blind.length ? `the summary of ${names(blind)} could not be read` : null].filter(Boolean).join(' and ');
    return unread('roles', what, why, lost.length ? ACT.wsSettings(lost[0]) : null);
  }
  if (!busy.length) return make('roles', what, 'green', 'No agent session runs in any workspace.', null);
  const parts = busy.map((r) => {
    const list = policiesBy[r.slug];
    const variants = list.reduce((n, p) => n + (Array.isArray(p?.variants) ? p.variants.length : 0), 0);
    return `${r.slug}: ${plural(list.length, 'role', 'roles')}, ${plural(variants, 'variant', 'variants')}`;
  });
  const idle = rows.length - busy.length;
  return make('roles', what, 'green', `${parts.join('; ')}.${idle > 0 ? ` The other ${num(idle)} run no session.` : ''}`, null);
}

// ---- 7. auxiliary model roles in use are assigned ------------------------------------------------------------------------------------

// The auxiliary roles the server reads (views/settings/workspace.js AUX_ROLES, the ones not marked `unconsumed`; configure.test.mjs keeps
// the two in step). A role "in use" is one the server resolves a provider for: it needs an endpoint and a model.
export const AUX_IN_USE = [
  { role: 'embeddings', label: 'Embeddings' },
  { role: 'summarization', label: 'Summarization' },
  { role: 'memory_distillation', label: 'Memory distillation' },
];

// checkAuxRoles({ scope, defaults }) — GET /api/workspaces/:slug/role-defaults. Look: a role in use has no endpoint or no model.
export function checkAuxRoles({ scope = null, defaults = null } = {}) {
  const what = 'Auxiliary model roles in use are assigned';
  const act = scope ? ACT.wsSettings(scope) : null;
  if (!scope) return unread('aux', what, 'no workspace is in scope');
  if (!Array.isArray(defaults)) return unread('aux', what, `the model roles of ${scope} could not be read`, act);
  const open = [];
  for (const a of AUX_IN_USE) {
    const row = defaults.find((d) => d?.role === a.role);
    if (!row?.endpointId || !row?.model) open.push(`${a.label.toLowerCase()} names no ${!row?.endpointId && !row?.model ? 'endpoint and no model' : !row?.endpointId ? 'endpoint' : 'model'}`);
  }
  if (open.length) return make('aux', what, 'look', `${num(AUX_IN_USE.length - open.length)} of ${num(AUX_IN_USE.length)}: ${open.join('; ')}.`, act);
  return make('aux', what, 'green', `${AUX_IN_USE.map((a) => a.label).join(', ')}: each names an endpoint and a model.`, act);
}

// ---- the seven together --------------------------------------------------------------------------------------------------------------

// setupChecks(input) -> the seven checks in the drawn order (the numbers are what a test and the section's data-check use).
//   { isAdmin, scope, rows, freshness, refused, principals, policies, sessions, caps, policiesBy, defaults }
export function setupChecks(input = {}) {
  const { isAdmin = false, scope = null, rows = [], freshness = null, refused = {}, principals = null, policies = null, sessions = null, caps = null, policiesBy = {}, defaults = null } = input;
  return [
    checkFresh({ scope, freshness, refused }),
    checkSecondAdmin({ principals }),
    checkDefaultVariants({ scope, policies }),
    checkMeteredFenced({ scope, policies }),
    checkSessionCap({ isAdmin, sessions, caps }),
    checkWorkspaceRoles({ rows, policiesBy }),
    checkAuxRoles({ scope, defaults }),
  ];
}

// The groups the section draws: red first, then look (a check not read is a look), green last and folded.
export function checkGroups(checks, { isAdmin = false } = {}) {
  const list = (Array.isArray(checks) ? checks : []).map((c) => ({ ...c, act: c.act && (!c.act.admin || isAdmin) ? c.act : null }));
  const rank = { red: 0, look: 1, green: 2 };
  const attention = list.filter((c) => c.state !== 'green').sort((a, b) => rank[a.state] - rank[b.state] || a.notRead - b.notRead);
  return { attention, green: list.filter((c) => c.state === 'green') };
}

// '2 to look at · 5 green' / '2 to look at · 5 green · 1 not read' / 'nothing to look at · 7 checks' (the panel's summary line). `look` counts the
// checks in state look (a check not read among them); `red` apart.
export function checksSummary(checks) {
  const list = Array.isArray(checks) ? checks : [];
  const green = list.filter((c) => c.state === 'green').length;
  const red = list.filter((c) => c.state === 'red').length;
  const unreadN = list.filter((c) => c.notRead).length;
  const look = list.length - green - red;
  if (!list.length) return { red, look, green, notRead: unreadN, text: 'no check' };
  if (green === list.length) return { red, look, green, notRead: 0, text: `nothing to look at · ${num(list.length)} checks` };
  // red and look are both "to look at" (the group's own count); a check not read is named after them
  const parts = [`${num(red + look)} to look at`, green ? `${num(green)} green` : null, unreadN ? `${num(unreadN)} not read` : null];
  return { red, look, green, notRead: unreadN, text: parts.filter(Boolean).join(' · ') };
}

// ---- Who may do what -----------------------------------------------------------------------------------------------------------------------

// GET /api/principals stays open to every member, so the hub no longer learns "not allowed" from a
// refusal; it reads the standing it already knows — GET /api/me: `isAdmin` and, per workspace, `canMaintain` (role >= Maintainer, the
// floor the role-policy routes enforce; the same field views/settings/rolePolicyTransfer.js canApplyPolicies reads). A /api/me without
// `canMaintain` (an older daemon) reads as "not a Maintainer": what is hidden stays hidden.
//   maintainsIn(me, slug)  an administrator, or a Maintainer of that workspace
//   maintainsAny(me)       an administrator, or a Maintainer of at least one workspace
export function maintainsIn(me, slug) {
  if (!me) return false;
  if (me.isAdmin === true) return true;
  return Array.isArray(me.workspaces) && me.workspaces.some((w) => w?.slug === slug && w.canMaintain === true);
}
export function maintainsAny(me) {
  if (!me) return false;
  if (me.isAdmin === true) return true;
  return Array.isArray(me.workspaces) && me.workspaces.some((w) => w?.canMaintain === true);
}

// peopleRights(principals, workspaces) — the people table: every principal not revoked, A to Z, with one cell per workspace.
//   cell 'write'  reads and writes (an instance admin sees and changes every workspace, so every cell of an admin is 'write')
//   cell 'read'   a member without write
//   cell 'none'   no membership
//   -> { admins, rows: [{ slug, label, isAdmin, standing, cells: { [workspaceSlug]: 'write'|'read'|'none' } }] }; null for principals not read.
export function peopleRights(principals, workspaces = []) {
  if (!Array.isArray(principals)) return null;
  const live = principals.filter((p) => !p?.revokedAt);
  const admins = live.filter((p) => p.isAdmin === true).length;
  const rows = live.map((p) => {
    const memberships = Array.isArray(p.memberships) ? p.memberships : [];
    const cells = {};
    for (const w of workspaces) {
      const m = memberships.find((x) => x.workspace === w);
      cells[w] = p.isAdmin === true ? 'write' : !m ? 'none' : m.canWrite === true ? 'write' : 'read';
    }
    return {
      slug: p.slug, label: p.label || p.slug, isAdmin: p.isAdmin === true,
      standing: p.isAdmin === true ? (admins === 1 ? 'admin · the only one' : 'admin') : 'member', cells,
    };
  }).sort((a, b) => a.label.localeCompare(b.label));
  return { admins, rows };
}

// Orchestrator/PolicyGates.hpp RoleCapability: the server decodes the mask itself (`gateCapabilityNames` on a variant row); the bits are only
// the fallback for a row that carries the mask alone (the same table as views/settings/rolesPage.js GATE_BITS).
const GATE_BITS = [
  [1, 'close task'], [2, 'close task after gate'], [4, 'write primary checkout'], [8, 'ff-merge primary'],
  [16, 'interrupt children'], [32, 'message users'], [64, 'interrupt lineage'], [128, 'own lane branch'],
];
export function gateNamesOf(policy) {
  const out = [];
  let mask = 0;
  for (const v of Array.isArray(policy?.variants) ? policy.variants : []) {
    if (Array.isArray(v?.gateCapabilityNames)) for (const n of v.gateCapabilityNames) if (typeof n === 'string' && n && !out.includes(n)) out.push(n);
    if (Number.isInteger(v?.gateCapabilities)) mask |= v.gateCapabilities;
  }
  if (!out.length) for (const [bit, name] of GATE_BITS) if ((mask & bit) !== 0) out.push(name);
  return out;
}

// rolesRights(policies, running) — the agent-roles table, one row per role in the order the server gave.
//   a cell: 'yes' | 'no' | 'unknown' (the row carries no `capabilities`: an older server), 'gate' (closes a task, but only after the gate),
//   launches: { on, depth } — the number after the tick is how deep the role may delegate.
//   running: Map policyKey -> running sessions, or null (not read: the cell says so).
export function rolesRights(policies, running = null) {
  if (!Array.isArray(policies)) return null;
  return policies.map((p) => {
    const caps = p?.capabilities && typeof p.capabilities === 'object' ? p.capabilities : null;
    const gate = gateNamesOf(p);
    const flag = (k) => (caps ? (caps[k] === true ? 'yes' : 'no') : 'unknown');
    const closes = gate.includes('close task') ? 'yes' : gate.includes('close task after gate') ? 'gate' : 'no';
    return {
      key: p.policyKey, name: roleName(p),
      variants: (Array.isArray(p.variants) ? p.variants : []).map((v) => v.variantKey).filter(Boolean),
      launches: { on: flag('delegate'), depth: Number.isInteger(p.maxDelegationDepth) ? p.maxDelegationDepth : null },
      messages: flag('notifyUsers'), transcripts: flag('readAllTranscripts'), metered: flag('launchMetered'),
      closes, merges: gate.includes('ff-merge primary') ? 'yes' : 'no',
      interrupts: gate.includes('interrupt children') || gate.includes('interrupt lineage') ? 'yes' : 'no',
      running: running instanceof Map ? (running.get(p.policyKey) ?? 0) : null,
    };
  });
}
