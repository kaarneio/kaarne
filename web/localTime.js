// SPDX-License-Identifier: AGPL-3.0-or-later
// The one formatter of the Work views' times: the server sends ISO-8601 UTC; the viewer reads the
// time of their own zone. Every function takes the zone as its LAST argument:
//   undefined / null  the browser's own zone (the default every call site uses today);
//   'UTC' | 'Z'       UTC;
//   a number          a fixed offset from UTC in MINUTES (+120 = UTC+2, -480 = UTC-8) - what the unit tests pass;
//   an IANA name      'Europe/Helsinki', through Intl (DST-correct at that instant).
// A later "UTC / local" option is therefore one argument at one call site. Parsing a stamp is NOT done here (each view keeps
// its own reader); these take milliseconds.

const DOW = ['Sunday', 'Monday', 'Tuesday', 'Wednesday', 'Thursday', 'Friday', 'Saturday'];
const MON = ['Jan', 'Feb', 'Mar', 'Apr', 'May', 'Jun', 'Jul', 'Aug', 'Sep', 'Oct', 'Nov', 'Dec'];
const d2 = (n) => String(n).padStart(2, '0');

const dtfCache = new Map();
function ianaOffsetMinutes(ms, name) {
  let f = dtfCache.get(name);
  if (!f) {
    f = new Intl.DateTimeFormat('en-US', {
      timeZone: name, hourCycle: 'h23', year: 'numeric', month: 'numeric', day: 'numeric', hour: 'numeric', minute: 'numeric', second: 'numeric',
    });
    dtfCache.set(name, f);
  }
  const p = {};
  for (const x of f.formatToParts(new Date(ms))) p[x.type] = Number(x.value);
  const asUtc = Date.UTC(p.year, p.month - 1, p.day, p.hour % 24, p.minute, p.second);
  return Math.round((asUtc - Math.floor(ms / 1000) * 1000) / 60000);
}

// The offset (minutes east of UTC) of `zone` at the instant `ms`.
export function zoneOffsetMinutes(ms, zone) {
  if (zone == null) return -new Date(ms).getTimezoneOffset();
  if (typeof zone === 'number') return zone;
  if (zone === 'UTC' || zone === 'Z') return 0;
  return ianaOffsetMinutes(ms, String(zone));
}

// The wall-clock parts of an instant in `zone`: { year, month (0-11), day, dow (0 = Sunday), hour, minute }.
export function zoneParts(ms, zone) {
  const d = new Date(ms + zoneOffsetMinutes(ms, zone) * 60000);
  return { year: d.getUTCFullYear(), month: d.getUTCMonth(), day: d.getUTCDate(), dow: d.getUTCDay(), hour: d.getUTCHours(), minute: d.getUTCMinutes() };
}

// 'YYYY-MM-DD' of the day the instant falls on in `zone` (the key History groups by).
export function dayKeyIn(ms, zone) {
  const p = zoneParts(ms, zone);
  return `${p.year}-${d2(p.month + 1)}-${d2(p.day)}`;
}

// "09:32" - no zone letter.
export function clockIn(ms, zone) {
  const p = zoneParts(ms, zone);
  return `${d2(p.hour)}:${d2(p.minute)}`;
}

// "09:32" for a time on the same (local) day as `now`, "Oct 20 09:32" for any other day.
export function whenIn(ms, now, zone) {
  const nowMs = now instanceof Date ? now.getTime() : Number(now);
  if (dayKeyIn(ms, zone) === dayKeyIn(nowMs, zone)) return clockIn(ms, zone);
  const p = zoneParts(ms, zone);
  return `${MON[p.month]} ${p.day} ${clockIn(ms, zone)}`;
}

// "Monday, Nov 9" (the year is added, ", 2025", when it is not the year of `now`); a day header.
export function dayHeadingIn(ms, now, zone) {
  const nowMs = now instanceof Date ? now.getTime() : Number(now);
  const p = zoneParts(ms, zone);
  return `${DOW[p.dow]}, ${MON[p.month]} ${p.day}${p.year === zoneParts(nowMs, zone).year ? '' : `, ${p.year}`}`;
}

// "Monday, Nov 9" with no year at all (the "Added ..." group label of the Tasks section).
export function dayNameIn(ms, zone) {
  const p = zoneParts(ms, zone);
  return `${DOW[p.dow]}, ${MON[p.month]} ${p.day}`;
}

// The hover text of a time: the exact UTC ISO text, so a time quoted from git or a log can still be matched.
export function utcTitle(ms) {
  return Number.isFinite(ms) ? new Date(ms).toISOString() : '';
}
