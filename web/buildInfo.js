// SPDX-License-Identifier: AGPL-3.0-or-later
// The dashboard footer's
// build-identity label, from GET /api/status's `version` block
// ({ version, commit, dirty, buildTime, startedAt, ... }). Pure: no DOM, no
// network, so it is testable with node:test (buildInfo.test.mjs).

// "2026-09-30T16:12:03Z" -> "16:12Z"; anything unparseable -> null.
export function clockZ(iso) {
  const m = typeof iso === 'string' ? /T(\d{2}:\d{2})/.exec(iso) : null;
  return m ? `${m[1]}Z` : null;
}

// The one reader of the version string in a status/version block: its `version` key. undefined when it is not there.
export function versionName(version) {
  return version?.version ?? undefined;
}

// "v0.3.0-dev · 1a2b3c4 · up since 16:12Z" — each part is dropped when the
// server did not send it. A dirty build
// reads "1a2b3c4+dirty".
export function buildLabel(version) {
  const name = versionName(version);
  if (!name) return '';
  const parts = [`v${name}`];
  if (version.commit) parts.push(version.dirty ? `${version.commit}+dirty` : version.commit);
  const up = clockZ(version.startedAt);
  if (up) parts.push(`up since ${up}`);
  return parts.join(' · ');
}

// Tooltip: the parts the footer label leaves out.
export function buildTitle(version) {
  if (!versionName(version)) return '';
  const lines = [];
  if (version.commit) lines.push(`commit ${version.commit}${version.dirty ? ' (tracked changes at build time)' : ''}`);
  if (version.buildTime) lines.push(`built ${version.buildTime}`);
  if (version.startedAt) lines.push(`daemon started ${version.startedAt}`);
  return lines.join('\n');
}

// The footer's `version` block after the daemon answered GET /api/version with another build
// (same web fingerprint, other commit): the build fields come from the new answer, every other field stays.
export function mergeBuild(version, answer) {
  if (!answer || typeof answer !== 'object') return version;
  const next = { ...(version ?? {}) };
  for (const k of ['version', 'commit', 'dirty', 'buildTime', 'startedAt']) if (answer[k] !== undefined) next[k] = answer[k];
  return next;
}
