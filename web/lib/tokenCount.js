// SPDX-License-Identifier: AGPL-3.0-or-later
// The one token-count parser/formatter the
// web settings share. Human shorthand in, exact integer out:
//
//   parseTokenCount("25M")        -> { ok: true, value: 25000000 }
//   parseTokenCount("1.5M")       -> 1500000
//   parseTokenCount("250K")       -> 250000
//   parseTokenCount("1B")         -> 1000000000
//   parseTokenCount("1 000 000")  -> 1000000   (digits grouped in threes; "," works too)
//   formatTokenCount(25000000)    -> "25M"
//   formatTokenCount(1234567)     -> "1234567" (not a clean multiple of K: the integer as-is)
//
// Exact by construction: all arithmetic is BigInt on the digit string, never
// floating-point scaling. A fraction that is not whole after scaling ("1.0000001M",
// "1.5") is refused, never rounded. The payload the API receives is always the
// integer; the shorthand exists only in the UI.
//
// Pure module (no DOM) so node:test covers it directly; the input widget that
// uses it lives in web/ui/tokenCountInput.js.

export const TOKEN_MAX = Number.MAX_SAFE_INTEGER;

// The accepted forms, shown as help text next to every token field.
export const TOKEN_HELP = 'Accepts 1000000, 1 000 000, 250K, 1.5M or 1B (K = thousand, M = million, B = billion). ' +
  'The exact integer is shown beside the field as you type.';

const SCALE = { '': 0, K: 3, M: 6, B: 9 };

// number: digits, optionally grouped in threes by a space (incl. no-break/narrow
// no-break) or a comma, then an optional decimal part, then optional letters.
const SHAPE = /^(\d{1,3}(?:[ ,  ]\d{3})+|\d+)(?:\.(\d+))?\s*([A-Za-z]*)$/;

const MESSAGES = {
  empty: 'Enter a token count, for example 1000000, 1 000 000, 250K, 1.5M or 1B.',
  negative: 'A token count cannot be negative.',
  not_a_number: 'Not a token count. Use digits, optionally with K, M or B after them (for example 25M or 250K).',
  unknown_suffix: 'Unknown suffix. Use K (thousand), M (million) or B (billion), or write the integer out.',
  fraction: 'Not a whole number of tokens after scaling. Write the exact integer instead.',
  too_large: `Too large: the most a token count can hold is ${TOKEN_MAX}.`,
  below_min: 'Below the minimum.',
  above_max: 'Above the maximum.',
};

function fail(code, extra = '') {
  return { ok: false, code, message: extra ? `${MESSAGES[code]} ${extra}` : MESSAGES[code] };
}

/**
 * Parse one human token count into an exact safe integer.
 * opts: { min = 0, max = TOKEN_MAX, allowMinusOne = false } — allowMinusOne admits
 * the literal "-1" sentinel (the runtime knob's "model limit"), and nothing else negative.
 * Returns { ok: true, value } or { ok: false, code, message } — never throws.
 */
export function parseTokenCount(raw, { min = 0, max = TOKEN_MAX, allowMinusOne = false } = {}) {
  const text = String(raw ?? '').trim();
  if (text === '') return fail('empty');
  if (text === '-1' && allowMinusOne) return { ok: true, value: -1 };
  if (text.startsWith('-')) return fail('negative');
  const m = SHAPE.exec(text);
  if (!m) return fail('not_a_number');
  const suffix = m[3].toUpperCase();
  if (!Object.hasOwn(SCALE, suffix)) return fail('unknown_suffix', `"${m[3]}" is not one.`);
  const scale = SCALE[suffix];
  const intDigits = m[1].replace(/[ ,  ]/g, '');
  const fracDigits = m[2] ?? '';
  // Put the scaled decimal point after intDigits + scale digits, padding with zeros.
  const digits = intDigits + fracDigits;
  const point = intDigits.length + scale;
  const padded = digits.length < point ? digits + '0'.repeat(point - digits.length) : digits;
  const whole = padded.slice(0, point);
  const rest = padded.slice(point);
  if (/[1-9]/.test(rest)) return fail('fraction');
  const big = BigInt(whole === '' ? '0' : whole);
  if (big > BigInt(TOKEN_MAX)) return fail('too_large');
  const value = Number(big);
  if (value < min) return fail('below_min', `The minimum is ${min}.`);
  if (value > max) return fail('above_max', `The maximum is ${max}.`);
  return { ok: true, value };
}

/**
 * The shorthand for an exact integer: the largest of K/M/B whose one-decimal
 * step divides it exactly ("25M", "1.5M", "1B", "250K"); otherwise the integer
 * unchanged. Negative values (the -1 sentinel) are returned unchanged.
 * formatTokenCount(parseTokenCount(s).value) round-trips for every parsed value.
 */
export function formatTokenCount(n) {
  if (!Number.isSafeInteger(n)) throw new RangeError(`formatTokenCount needs a safe integer, got ${n}`);
  if (n < 0) return String(n);
  const big = BigInt(n);
  for (const [unit, name] of [[1000000000n, 'B'], [1000000n, 'M'], [1000n, 'K']]) {
    if (big < unit) continue;
    const tenth = unit / 10n;
    if (big % tenth !== 0n) continue;
    const tenths = big / tenth;          // exact: the count in tenths of the unit
    const whole = tenths / 10n;
    const dec = tenths % 10n;
    return dec === 0n ? `${whole}${name}` : `${whole}.${dec}${name}`;
  }
  return String(n);
}

/** The exact side of the live preview: the integer, ungrouped, as the API will receive it. */
export function exactTokenCount(n) {
  return String(n);
}

/** "1000000 | 1M" — the exact integer and its shorthand side by side ("1000000" alone when they are the same). */
export function tokenCountPreview(n) {
  const short = formatTokenCount(n);
  return short === String(n) ? String(n) : `${exactTokenCount(n)} | ${short}`;
}
