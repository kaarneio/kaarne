// SPDX-License-Identifier: AGPL-3.0-or-later
// The one token-budget/limit input.
//
// A text box that takes the human shorthand (25M, 1.5M, 250K, 1B, 1 000 000)
// and shows, live as the user types, the exact integer and its shorthand side
// by side ("1000000 | 1M"), or the parse error inline. The API still receives
// the integer: read() returns it, integerText() gives the canonical digits for
// draft objects that are later validated as strings.
//
//   const ctl = tokenCountInput({ label, value, min, max, allowBlank, allowMinusOne, dataKey, ariaLabel, disabled, help });
//   ctl.node        — the <label class="field"> to place in a form
//   ctl.input       — the <input> (carries dataKey / aria-label / disabled)
//   ctl.read()      — { ok, value } (value null when blank and allowed) or { ok: false, code, message };
//                     also shows or clears the inline error
//   ctl.integerText() — String(value) when it parses, else the raw text (so a bad value still reaches the existing validator)

import { el, replace } from '../dom.js';
import { parseTokenCount, tokenCountPreview, TOKEN_HELP } from '../lib/tokenCount.js';

export function tokenCountInput({
  label = '',
  value = null,
  min = 0,
  max,
  allowBlank = true,
  allowMinusOne = false,
  blankText = 'no limit',
  placeholder,
  dataKey,
  ariaLabel,
  disabled = false,
  help = null,
  className = '',
} = {}) {
  const attrs = {
    type: 'text', inputmode: 'numeric', autocomplete: 'off', spellcheck: 'false',
    class: `field token-count-input mono${className ? ` ${className}` : ''}`,
    'aria-label': ariaLabel ?? label,
    placeholder,
    'data-key': dataKey,
    disabled,
    value: value == null ? '' : String(value),
  };
  // el() writes undefined as the string "undefined": drop unset attributes first.
  for (const k of Object.keys(attrs)) if (attrs[k] === undefined) delete attrs[k];
  const input = el('input', attrs);
  const preview = el('p', { class: 'token-count-preview mono', 'data-role': 'token-preview', 'aria-live': 'polite' });
  // `field-error` only while an error is shown: the form kit counts .field-error nodes to place server errors.
  const error = el('p', { class: 'token-count-error', role: 'alert', 'data-role': 'token-error' });
  const opts = { min, max: max ?? Number.MAX_SAFE_INTEGER, allowMinusOne };

  function parse() {
    const text = input.value.trim();
    if (text === '') {
      return allowBlank ? { ok: true, value: null, blank: true } : { ok: false, code: 'empty', message: 'Enter a token count.' };
    }
    return parseTokenCount(text, opts);
  }

  // replace() (the house helper) rather than textContent =: every view's DOM kit supports it.
  function showError(message) {
    replace(error, message);
    error.className = message ? 'field-error token-count-error' : 'token-count-error';
  }

  function draw(r) {
    if (r.ok && r.blank) { replace(preview, blankText); showError(''); return; }
    if (r.ok) { replace(preview, tokenCountPreview(r.value)); showError(''); return; }
    replace(preview);
    showError(r.message);
  }

  const onEdit = () => draw(parse());
  input.addEventListener('input', onEdit);
  input.addEventListener('change', onEdit);
  draw(parse());

  const node = el('label', { class: 'field token-count-field' },
    el('span', {}, label),
    input,
    preview,
    help ? el('p', { class: 'field-help' }, help) : null,
    error);

  return {
    node,
    input,
    /** The current parse without touching the inline error. */
    parse,
    /** Parse, show or clear the inline error, return the result. */
    read() { const r = parse(); draw(r); return r; },
    /** Canonical digits when the text parses; the raw text otherwise. */
    integerText() {
      const r = parse();
      if (r.ok) return r.value == null ? '' : String(r.value);
      return input.value;
    },
  };
}

/** The help line every token field carries: the accepted forms. */
export const TOKEN_FIELD_HELP = TOKEN_HELP;
