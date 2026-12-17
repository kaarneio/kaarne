// SPDX-License-Identifier: AGPL-3.0-or-later
// A user's force-rotate, shared by
// the session composer (/rotate, /iterate force) and the Rotate now button on a
// lead_no_successor notification. POST /api/agent-sessions/:id/rotate only
// records the request: the daemon's rotation pass performs it, so every outcome
// here is a sentence about what will happen, never a claim that it happened.
import { api, ApiError, friendlyMessage } from '../api.js';

// The composer's commands: `/rotate` and `/iterate force`. Anything
// else (`/rotate now please`) is an ordinary message to the agent.
export function isRotateCommand(text) {
  return /^\/(rotate|iterate\s+force)$/.test(String(text ?? '').trim());
}

// { kind: 'accepted' | 'deferred' | 'rotated' | 'error', message }. Never throws.
export async function requestRotation(sessionId) {
  try {
    const out = await api.post(`/api/agent-sessions/${encodeURIComponent(sessionId)}/rotate`, {});
    if (out?.alreadyRotated) {
      return { kind: 'rotated', message: `Already rotated: ${out.successorSessionId} continues this session.` };
    }
    return { kind: 'accepted', message: out?.inProgress ? 'A rotation of this session is already launching.' : 'Rotation requested: a successor takes over at the session\'s next rest, within 5 minutes. Its handoff is written by the daemon.' };
  } catch (e) {
    if (e instanceof ApiError && e.code === 'rotation_deferred') return { kind: 'deferred', message: e.message };
    return { kind: 'error', message: friendlyMessage(e) };
  }
}
