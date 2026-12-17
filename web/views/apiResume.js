// SPDX-License-Identifier: AGPL-3.0-or-later
// What the board and the Needs-you card say about a model API error and the
// daemon's auto-resume of it. DOM-free where it can be: the wording is a pure function of the row so a test pins every state.
//
// The row (GET /api/agent-sessions):
//   lastHarnessError  {message, class, status, harnessRetries, harnessMaxRetries, timestamp} | null   the turn the harness gave up on
//   apiResume         {state, attempts, class, nextAt, lastError} | null
//                     state: scheduled | resuming | gave_up | needs_owner | cancelled; `attempts` = resume messages already sent
//   Also sent by the server (AgentSessionJson.cpp), and still read DEFENSIVELY (null, absent or a fixture row all work):
//   apiResume.maxAttempts   the episode's ceiling, so "auto-resume 2/3" can say /3 (without it the badge says "auto-resume 2").
//                           Sent whenever apiResume is; a number (api_resume_max_attempts: the class's attempt count, 0 for
//                           needs_owner classes) or null when the auto-resume settings could not be read or the record has no class
//   harnessRetrying         {attempt, max} while api_retry lines arrive for the running turn; Claude rows only (a codex row
//                           always gets null). Sent on every row: null unless the row is running and attempt >= 1
//   leadDown                null, or {leadSessionId, since, class, state, nextAt} on a child whose lead is in an auto-resume
//                           episode; this file also accepts an ISO time, {since|at|timestamp} or true
//
// The states and their tone:
//   harness retrying n/m                                          grey      api_retry lines are still arriving
//   API error 529 (harness gave up 7/7) - auto-resume 2/3 at HH:MMZ   amber     scheduled; "... auto-resume 2/3 sent" once resuming
//   gave up - needs you                                           red + a "Resume now" button
//   auth: OAuth expired | usage cap | ...                         red      needs_owner, by its class
//   lead down since HH:MMZ                                        grey      on a child row

import { api as defaultApi, ApiError, friendlyMessage } from '../api.js';
import { el, badge } from '../dom.js';
import { notify } from '../ui/notices.js';

const enc = encodeURIComponent;

export const API_RESUME_STATES = Object.freeze(['scheduled', 'resuming', 'gave_up', 'needs_owner']);

// needs_owner's words by class: what the user has to fix. Any other class reads as its own name.
const NEEDS_OWNER_LABEL = { auth: 'auth: OAuth expired', usage_cap: 'usage cap', bad_request: 'bad request' };

const finite = (n) => Number.isFinite(n) && n >= 0;

/** "14:05Z" from an ISO time, or '' when it is not one. */
export function hhmmZ(iso) {
  const ms = Date.parse(iso ?? '');
  return Number.isNaN(ms) ? '' : `${new Date(ms).toISOString().slice(11, 16)}Z`;
}

/** The error half of the amber label: "API error 529 (harness gave up 7/7)". */
export function apiErrorPhrase(row) {
  const e = row?.lastHarnessError;
  const cls = e?.class || row?.apiResume?.class || 'unknown';
  const what = `API error ${e?.status > 0 ? e.status : cls}`;
  return e?.harnessMaxRetries > 0 ? `${what} (harness gave up ${e.harnessRetries}/${e.harnessMaxRetries})` : what;
}

/**
 * The auto-resume badge of a row: { state, tone, label, title, resumeNow } or null when the row has no active or ended episode
 * (a cancelled one reads as the ordinary "API error" badge). `tone` is a dom.js badge tone.
 */
export function apiResumeInfo(row) {
  const r = row?.apiResume;
  if (!r || typeof r !== 'object' || !API_RESUME_STATES.includes(r.state)) return null;
  const error = apiErrorPhrase(row);
  const max = finite(r.maxAttempts) && r.maxAttempts > 0 ? `/${r.maxAttempts}` : '';
  const sent = finite(r.attempts) ? r.attempts : 0;
  const at = hhmmZ(r.nextAt);
  const detail = r.lastError ? ` ${r.lastError}` : '';
  if (r.state === 'scheduled') {
    return {
      state: r.state, tone: 'warning', resumeNow: false,
      label: `${error} - auto-resume ${sent + 1}${max}${at ? ` at ${at}` : ''}`,
      title: `The daemon resumes this session by itself${at ? ` at ${at}` : ''} (resume ${sent + 1}${max}).${detail}`,
    };
  }
  if (r.state === 'resuming') {
    return {
      state: r.state, tone: 'warning', resumeNow: false,
      label: `${error} - auto-resume ${Math.max(sent, 1)}${max} sent`,
      title: `The daemon sent resume ${Math.max(sent, 1)}${max} and waits for a real turn.${detail}`,
    };
  }
  if (r.state === 'gave_up') {
    return {
      state: r.state, tone: 'critical', resumeNow: true,
      label: 'gave up - needs you',
      title: `Auto-resume gave up after ${sent} attempt${sent === 1 ? '' : 's'} (${error}); the process is kept.${detail}`,
    };
  }
  const cls = r.class || row?.lastHarnessError?.class || 'unknown';
  return {
    state: r.state, tone: 'critical', resumeNow: false,
    label: NEEDS_OWNER_LABEL[cls] ?? cls.replace(/_/g, ' '),
    title: `Not retried: ${cls} is not healed by waiting, it needs you.${detail}`,
  };
}

/** "harness retrying 3/10" while the running turn's api_retry lines arrive: { label, title } or null. */
export function harnessRetryInfo(row) {
  const h = row?.harnessRetrying;
  if (!h || typeof h !== 'object' || !finite(h.attempt) || h.attempt < 1) return null;
  const max = finite(h.max) && h.max > 0 ? `/${h.max}` : '';
  return { label: `harness retrying ${h.attempt}${max}`, title: 'The model API failed; the harness is retrying the call itself before it gives up.' };
}

/** "lead down since 14:05Z" for a child whose lead is down: { label, title } or null. */
export function leadDownInfo(row) {
  const v = row?.leadDown;
  if (!v) return null;
  const since = hhmmZ(typeof v === 'string' ? v : (v.since ?? v.at ?? v.timestamp));
  return { label: since ? `lead down since ${since}` : 'lead down', title: 'The session that launched this one is down; it reports nowhere until its lead is back.' };
}

/**
 * Resume now, by the routes the composer and the resume panel use: a live process gets the "continue" message
 * (POST .../messages); one with nothing live behind it answers 409 not_live and is resumed (POST .../resume) and told to continue.
 * Never throws: { ok, message }.
 */
export const RESUME_NOW_TEXT = 'Continue where you stopped (resumed by hand after a model API error).';
export async function resumeNow(sessionId, { api = defaultApi } = {}) {
  const base = `/api/agent-sessions/${enc(sessionId)}`;
  try {
    await api.post(`${base}/messages`, { text: RESUME_NOW_TEXT });
    return { ok: true, message: 'Sent: the session continues where it stopped.' };
  } catch (e) {
    if (!(e instanceof ApiError) || e.code !== 'not_live') return { ok: false, message: friendlyMessage(e) };
  }
  try {
    const out = await api.post(`${base}/resume`, {});
    if (out?.rotated && typeof out.successorSessionId === 'string') {
      return { ok: true, message: `A fresh successor (${out.successorSessionId}) was started: this session's context was over its threshold.` };
    }
  } catch (e) {
    return { ok: false, message: friendlyMessage(e) };
  }
  try {
    await api.post(`${base}/messages`, { text: RESUME_NOW_TEXT });
    return { ok: true, message: 'Resumed and told to continue.' };
  } catch (e) {
    return { ok: true, message: `Resumed; it did not take the message yet (${friendlyMessage(e)}). Send it one.` };
  }
}

/** The "Resume now" button for a session; one press, the answer in a toast. `after()` runs on success. */
export function resumeNowButton(sessionId, { api = defaultApi, after = () => {}, label = 'Resume now' } = {}) {
  const btn = el('button', {
    class: 'btn btn-sm orch-api-resume-now', type: 'button', 'data-resume-now': sessionId,
    title: 'Resume this session now: it is sent "continue" (a stopped process is resumed first)',
  }, label);
  btn.addEventListener('click', async (ev) => {
    ev.preventDefault();
    ev.stopPropagation(); // the row it sits on opens the session
    btn.disabled = true;
    const r = await resumeNow(sessionId, { api });
    notify(r.message, { variant: r.ok ? 'success' : 'error' });
    if (r.ok) after(); else btn.disabled = false;
  });
  return btn;
}

/** The row's auto-resume nodes, in the order the board shows them: [badge span, Resume now button?] -- or []. */
export function apiResumeNodes(row) {
  const info = apiResumeInfo(row);
  if (!info) return [];
  const nodes = [el('span', { class: `orch-api-resume orch-api-resume-${info.state.replace('_', '-')}`, 'data-api-resume': info.state, title: info.title },
    badge(info.tone, info.label))];
  if (info.resumeNow && row.sessionId) nodes.push(resumeNowButton(row.sessionId));
  return nodes;
}
