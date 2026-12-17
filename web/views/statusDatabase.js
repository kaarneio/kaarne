// SPDX-License-Identifier: AGPL-3.0-or-later
// describeDatabase(status) -- the storage half of GET /api/status, read BY TYPE.
//
// The daemon types the storage
// measurements per backend -- `storage.backend` names the backend ("sqlite" | "postgres" | ...) and the
// `database` block carries the key set that backend defines. The reader switches on the backend, renders
// only what is present, and never turns "absent" into "unknown/critical":
//   * a key ABSENT  = this backend has no such concept (or it is not shown to this role) -> no row;
//   * a key null    = the backend has it but this role could not read it -> a muted "—" row with a title;
//   * no backend at all (an old daemon, the mock, the landing fixtures) = sqlite, read from the legacy keys;
//   * an unknown backend = the common rows only (engine, round trip, size); it never throws.
// The backend/engineVersion/latencyMs/target keys are read from the `storage` block (design §3.1) and, as a
// fallback, from `database` itself, so either spelling of the discriminator renders the same.
//
// DOM-free on purpose (plain data in, plain data out): views/status.js and views/overview.js turn the result
// into elements; web/statusDatabase.test.mjs runs it under plain `node --test`.

import { fmtBytes, fmtCount } from '../dom.js';

const NOT_READABLE = 'not readable by this database role';
const STANDBY_NOTICE = 'This database is a standby: kaarne cannot write.';
const NOT_WAL_NOTICE = 'The database did not get WAL journaling. On a network share this is the silent-corruption path — check where the database file actually lives before writing anything else to it.';

const ENGINE_NAMES = { sqlite: 'SQLite', postgres: 'PostgreSQL' };

const isNum = (v) => typeof v === 'number' && Number.isFinite(v);
const has = (o, k) => o != null && Object.prototype.hasOwnProperty.call(o, k);
const str = (v) => (typeof v === 'string' && v !== '' ? v : null);

function pick(storage, db, key) {
  if (has(storage, key)) return storage[key];
  if (has(db, key)) return db[key];
  return undefined;
}

// One row: `value` is the display text, or null for "present but unreadable" (rendered as a muted "—").
function row(key, label, value, extra = {}) {
  return value == null
    ? { key, label, value: null, muted: true, title: NOT_READABLE }
    : { key, label, value, ...extra };
}

function statsSince(iso) {
  const s = str(iso);
  if (!s) return null;
  const m = /^(\d{4}-\d{2}-\d{2})T(\d{2}:\d{2})/.exec(s);
  return m ? `${m[1]} ${m[2]} UTC` : s;
}

export function describeDatabase(status) {
  const storage = status && typeof status.storage === 'object' && status.storage ? status.storage : null;
  const db = status && typeof status.database === 'object' && status.database ? status.database : null;

  const declared = str(pick(storage, db, 'backend'));
  const backend = declared ? declared.toLowerCase() : 'sqlite';
  const engineName = ENGINE_NAMES[backend] ?? (declared ?? 'SQLite');
  const engineVersion = str(pick(storage, db, 'engineVersion'));
  const engineLabel = engineVersion ? `${engineName} ${engineVersion}` : engineName;
  const latencyMs = pick(storage, db, 'latencyMs');
  const target = str(pick(storage, db, 'target'));

  const out = {
    backend,
    // Name the engine row only when the daemon said what it is (a legacy payload has nothing to name).
    engineLabel: declared || engineVersion ? engineLabel : null,
    present: db != null || storage != null,
    sizeBytes: isNum(db?.sizeBytes) ? db.sizeBytes : null,
    sizeSub: '',
    journal: null,
    rows: [],
    summaryTail: engineLabel,
    overviewParts: [],
    warnings: [],
    healthBadge: null,
  };

  if (out.engineLabel) out.rows.push({ key: 'engine', label: 'Storage engine', value: engineLabel });
  if (isNum(latencyMs)) out.rows.push({ key: 'latency', label: 'Round trip', value: `${latencyMs < 10 ? latencyMs.toFixed(1) : Math.round(latencyMs)} ms` });
  if (target) out.rows.push({ key: 'target', label: 'Target', value: target, mono: true });

  const size = out.sizeBytes != null ? fmtBytes(out.sizeBytes) : null;

  if (backend === 'sqlite') {
    const mode = str(db?.journalMode)?.toLowerCase() ?? null;
    if (mode) out.journal = { mode, tone: mode === 'wal' ? 'good' : 'critical', label: mode === 'wal' ? 'WAL' : `${mode} — not WAL` };
    if (has(db, 'journalMode')) {
      out.rows.push(out.journal
        ? { key: 'journal', label: 'Journal mode', value: out.journal.label, tone: out.journal.tone, badge: true }
        : row('journal', 'Journal mode', null));
    }
    if (has(db, 'path')) out.rows.push(row('path', 'Database path', str(db.path), { mono: true }));
    if (mode && mode !== 'wal') {
      out.warnings.push({ tone: 'critical', text: NOT_WAL_NOTICE });
      out.healthBadge = { tone: 'critical', label: 'not WAL' };
    }
    if (isNum(db?.pageCount)) out.sizeSub = `${fmtCount(db.pageCount)} pages`;
    out.summaryTail = mode ? mode.toUpperCase() : engineLabel;
    out.overviewParts = [size, isNum(db?.pageCount) ? `${fmtCount(db.pageCount)} pages` : null, mode ? mode.toUpperCase() : null];
  } else if (backend === 'postgres') {
    if (has(db, 'schema')) out.rows.push(row('schema', 'Schema', str(db.schema), { mono: true }));
    if (has(db, 'walLevel')) out.rows.push(row('walLevel', 'WAL level', str(db.walLevel)));
    if (has(db, 'synchronousCommit')) out.rows.push(row('synchronousCommit', 'Synchronous commit', str(db.synchronousCommit)));
    if (has(db, 'numBackends') || has(db, 'maxConnections')) {
      const n = isNum(db.numBackends) ? fmtCount(db.numBackends) : null;
      const m = isNum(db.maxConnections) ? fmtCount(db.maxConnections) : null;
      out.rows.push(row('connections', 'Connections', n == null && m == null ? null : `${n ?? '—'} / ${m ?? '—'}`));
    }
    if (has(db, 'inRecovery')) {
      if (db.inRecovery === true) {
        out.rows.push({ key: 'role', label: 'Role', value: 'standby — read-only', tone: 'warning', badge: true });
        out.warnings.push({ tone: 'warning', text: STANDBY_NOTICE });
        out.healthBadge = { tone: 'warning', label: 'standby' };
      } else if (db.inRecovery === false) {
        out.rows.push({ key: 'role', label: 'Role', value: 'primary' });
      } else {
        out.rows.push(row('role', 'Role', null));
      }
    }
    if (has(db, 'cacheHitRatio')) out.rows.push(row('cacheHit', 'Cache hit', isNum(db.cacheHitRatio) ? `${(db.cacheHitRatio * 100).toFixed(1)} %` : null));
    if (has(db, 'xactCommit') || has(db, 'xactRollback') || has(db, 'deadlocks')) {
      const parts = [db.xactCommit, db.xactRollback, db.deadlocks].map((v) => (isNum(v) ? fmtCount(v) : null));
      out.rows.push(row('xact', 'Commits / rollbacks / deadlocks', parts.every((p) => p == null) ? null : parts.map((p) => p ?? '—').join(' / ')));
    }
    if (has(db, 'statsReset')) out.rows.push(row('statsReset', 'Stats since', statsSince(db.statsReset)));
    if (has(db, 'databaseSizeBytes')) out.rows.push(row('databaseSize', 'Whole-database size', isNum(db.databaseSizeBytes) ? fmtBytes(db.databaseSizeBytes) : null));
    if (isNum(db?.numBackends)) out.sizeSub = `${fmtCount(db.numBackends)} ${db.numBackends === 1 ? 'connection' : 'connections'}`;
    else if (db) out.sizeSub = 'Kaarne schema';
    out.overviewParts = [size, engineLabel];
  } else {
    // A backend this build has no arm for: the common rows only; the size tile still shows the neutral size.
    out.sizeSub = '';
    out.overviewParts = [size, engineLabel];
  }

  return out;
}
