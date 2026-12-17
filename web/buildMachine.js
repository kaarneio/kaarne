// SPDX-License-Identifier: AGPL-3.0-or-later
// The ONE adapter for GET /api/build-machine[?job=<jobId>]: the machine's gate
// facts, and a finished job's verdict lines. The route is authed like /api/build-jobs*, answers 404 {error:'not_found'} for an
// unknown ?job, and a daemon that does not have it yet answers 404 as well — so a read that fails is a state of its own,
// { read: false, reason }, and the panel says "not read": no empty slot and no made-up value (views/boardGate.js draws it).
//
// Answer shape (the fixture beside this module is web/mock/build_machine.json):
//   { machine: { gateLock: { held, owner, ownerState, ageSec, pidAlive, lastReclaim }, kaarneTests: [{ pid, sessionId, startedAt }],
//                ninja, cpuPct, nodeProcesses, queued: [...], concurrentPhases: [...], concurrentPhaseSlots,
//                webSlots: [...], webSlotCapacity, ... },
//     job?: { jobId, action, status, terminal, verdict, exitCode, doctestLines: [], totalsLines: [],
//             webSummary: { tests, pass, fail } | null, phases: [{ name, status, durationSec }] } }
// The shape may still move while the route is not on the deployed daemon: every field is read defensively here and nowhere else.
//
//   readBuildMachine({ http, jobId })   -> { read: true, machine, job } | { read: false, reason }
//   machineFacts(machine)               -> [{ key, label, text }] the facts the machine carries (a field that is absent is not drawn)
//   machineHolder(machine)              -> { text, stale } | null  who holds the gate lock, as the machine names it
//   verdictOf(job)                      -> { lines, phases, web } | null  what a finished job's card draws (null: nothing to draw)

import { api, ApiError } from './api.js';
import { fmtDateTime } from './dom.js';

export const BUILD_MACHINE_PATH = '/api/build-machine';
export const MACHINE_NOT_SERVED = 'this daemon does not serve /api/build-machine yet';

const isObject = (v) => v != null && typeof v === 'object' && !Array.isArray(v);
const count = (v) => (Array.isArray(v) ? v.length : null);
const whole = (v) => (Number.isFinite(Number(v)) && v !== null && v !== '' ? Number(v) : null);

function whyNotRead(e) {
  if (e instanceof ApiError && e.status === 404) return MACHINE_NOT_SERVED;
  return e instanceof ApiError ? e.message : 'the read failed';
}

export async function readBuildMachine({ http = api, jobId = null } = {}) {
  const path = jobId ? `${BUILD_MACHINE_PATH}?job=${encodeURIComponent(jobId)}` : BUILD_MACHINE_PATH;
  let body;
  try {
    body = await http.get(path, { fresh: true });
  } catch (e) {
    return { read: false, reason: whyNotRead(e) };
  }
  const machine = isObject(body?.machine) ? body.machine : null;
  const job = isObject(body?.job) ? body.job : null;
  if (!machine && !job) return { read: false, reason: 'the answer carried no machine facts' };
  return { read: true, machine, job };
}

// The gate lock's owner as the machine names it ("session-x (Verifier y) <ISO time> pid=<pid>"). A dead owner pid is stale.
export function machineHolder(machine) {
  const lock = machine?.gateLock;
  if (!isObject(lock) || !lock.held) return null;
  const text = typeof lock.owner === 'string' ? lock.owner.trim() : '';
  return text ? { text, stale: lock.pidAlive === false } : null;
}

function reclaimText(r) {
  if (r == null || r === '') return 'none';
  if (typeof r === 'string') return r;
  const at = r.at ? fmtDateTime(r.at) : '';
  const message = String(r.message ?? '').replace(/^gate lock reclaimed: /, '');
  return [at, message].filter(Boolean).join(' · ') || 'none';
}

// The six facts the job rows cannot give: kaarne_tests.exe, concurrent phases, web test slots, ninja.exe, node processes, last reclaim.
export function machineFacts(machine) {
  if (!isObject(machine)) return [];
  const out = [];
  const running = machine.kaarneTests;
  const tests = count(running);
  if (tests != null) {
    const since = tests && running[0]?.startedAt ? ` · since ${fmtDateTime(running[0].startedAt)}` : '';
    out.push({ key: 'kaarne_tests', label: 'kaarne_tests.exe', text: tests ? `${tests} run${tests === 1 ? '' : 's'}${since}` : 'none runs' });
  }
  const phases = count(machine.concurrentPhases);
  if (phases != null && whole(machine.concurrentPhaseSlots) != null) {
    out.push({ key: 'concurrent', label: 'Concurrent phases', text: `${phases} of ${whole(machine.concurrentPhaseSlots)} slots` });
  }
  const web = count(machine.webSlots);
  if (web != null && whole(machine.webSlotCapacity) != null) {
    out.push({ key: 'web_slots', label: 'Web test slots', text: `${web} of ${whole(machine.webSlotCapacity)} held` });
  }
  if (whole(machine.ninja) != null) out.push({ key: 'ninja', label: 'ninja.exe', text: whole(machine.ninja) ? `${whole(machine.ninja)} run` : 'none runs' });
  if (whole(machine.nodeProcesses) != null) out.push({ key: 'node', label: 'Node processes', text: String(whole(machine.nodeProcesses)) });
  if (isObject(machine.gateLock) && 'lastReclaim' in machine.gateLock) out.push({ key: 'reclaim', label: 'Last reclaim', text: reclaimText(machine.gateLock.lastReclaim) });
  return out;
}

// A finished job's card: the phases table, the lines that decide the verdict (the doctest summary lines, or a web test run's node
// totals) and a web run's counts. Nothing recorded yet (a running job, an empty answer) -> null: the card draws nothing for it.
export function verdictOf(job) {
  if (!isObject(job)) return null;
  const strings = (v) => (Array.isArray(v) ? v.filter((l) => typeof l === 'string' && l.trim()) : []);
  const lines = [...strings(job.doctestLines), ...strings(job.totalsLines)];
  const phases = (Array.isArray(job.phases) ? job.phases : []).filter(isObject).map((p) => ({
    name: String(p.name ?? ''), status: String(p.status ?? ''), took: whole(p.durationSec) != null ? `${Math.round(whole(p.durationSec))} s` : '',
  })).filter((p) => p.name);
  const w = job.webSummary;
  const web = isObject(w) && whole(w.tests) != null ? `${whole(w.pass) ?? 0} of ${whole(w.tests)} passed · ${whole(w.fail) ?? 0} failed` : '';
  return lines.length || phases.length || web ? { lines, phases, web } : null;
}
