// SPDX-License-Identifier: AGPL-3.0-or-later
// `.variant-pick`, THE control
// for "set the variant": one chip per execution variant, pressed = the accent, exactly one pressed.
// The same markup in every host: a role card's DEFAULT VARIANT (Settings / workspace
// settings) and a task row's preference (taskPreferredVariant.js, first chip = "role default").
//
// Rules it carries from the rulings: an unavailable / disabled variant is LISTED, dimmed, its reason in
// the tooltip — never hidden, never swapped for another; a pick the server refuses snaps
// the pressed chip back to the true value and hands the error to the caller.
//
// Pure DOM over el() (server strings go through text nodes only); no fetch of its own — the caller
// injects `onPick(value)` (a Promise; reject = refused).

import { el } from '../../dom.js';

// The dot tone of one variant: good = available, off = disabled or unavailable, pending = enabled-looking
// but not approved yet. A chip spec may give `tone` itself (the task host's "role default" chip is good).
export function variantTone(v) {
  if (!v) return 'good';
  const reasons = Array.isArray(v.unavailableReasons) ? v.unavailableReasons : [];
  if (v.enabled === false && v.approved === false) return 'pending';
  if (v.enabled === false || v.available === false || reasons.length) return 'off';
  return 'good';
}

// One chip spec per variant of a policy: { value, key, sub, tone, title }.
export function variantChipSpecs(variants) {
  return (Array.isArray(variants) ? variants : []).filter((v) => v?.variantKey).map((v) => {
    const reasons = Array.isArray(v.unavailableReasons) ? v.unavailableReasons : [];
    const tone = variantTone(v);
    const sub = [v.harness, v.model].filter(Boolean).join(' · ');
    const title = tone === 'good'
      ? `${v.label || v.variantKey} — available`
      : (reasons[0] || (tone === 'pending' ? 'not approved yet' : 'disabled'));
    return { value: v.variantKey, key: v.variantKey, sub, tone, title };
  });
}

// variantPick({ chips, value, label, onPick, onError, className?, title?, readOnly? }) -> the node. `node.pickValue()` reads the pressed value.
//   chips: [{ value, key, sub?, tone?: 'good'|'off'|'pending', title? }]
//   readOnly: the role card at rest — the chips show the value (one pressed),
//   every chip is disabled and a click sends nothing; the card's Edit makes it live.
export function variantPick({ chips = [], value = '', label = 'Variant', onPick = null, onError = null, className = '', title = null, readOnly = false } = {}) {
  let current = value ?? '';
  let busy = false;
  const host = el('div', { class: `variant-pick${className ? ` ${className}` : ''}${readOnly ? ' is-readonly' : ''}`, role: 'group', 'aria-label': label, title,
    'aria-disabled': readOnly ? 'true' : null });
  const buttons = chips.map((c) => {
    const tone = c.tone || 'good';
    const btn = el('button', {
      type: 'button',
      class: 'chip' + (tone === 'off' ? ' is-off' : tone === 'pending' ? ' is-pending' : ''),
      title: c.title || null,
      'aria-label': `${label}: ${c.key}`,
      'aria-pressed': 'false',
      dataset: { value: c.value },
      disabled: readOnly,
    }, el('span', { class: 'vp-dot', 'aria-hidden': 'true' }), el('span', { class: 'vp-key' }, c.key), c.sub ? el('small', {}, c.sub) : null);
    btn.addEventListener('click', () => pick(c.value));
    return btn;
  });
  function paint() {
    for (const b of buttons) b.setAttribute('aria-pressed', b.dataset.value === current ? 'true' : 'false');
  }
  async function pick(next) {
    if (readOnly || busy || next === current) return;
    busy = true;
    for (const b of buttons) b.disabled = true;
    const before = current;
    current = next;
    paint();
    try {
      if (onPick) await onPick(next);
    } catch (e) {
      current = before; // snap back to the truth
      onError?.(e);
    } finally {
      busy = false;
      for (const b of buttons) b.disabled = false;
      paint();
    }
  }
  host.append(...buttons);
  paint();
  host.pickValue = () => current;
  return host;
}
