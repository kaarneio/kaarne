// SPDX-License-Identifier: AGPL-3.0-or-later
// CODE-COPY: every rendered code block carries a Copy button in its top-right corner. Pasting a rendered release
// note loses its markdown (the formatting does not survive a paste), so the raw text of the block is one click away instead.
//
// The block is wrapped, not edited: <div class="code-copy-wrap"><pre>…</pre><button class="code-copy-btn">Copy</button></div>.
// The button sits OUTSIDE the <pre> (the pre scrolls sideways and clips: a button inside would scroll away with the text, and the
// pre's textContent, which is what is copied, would then include the button's own label). The wrapper carries the position.
//
// Used by render/markdown.js (static and streaming; after sanitising, so the sanitiser's allow-list is untouched) and by
// render/messageBody.js (a thread / channel post's fenced block). Sharing one helper is the point: one look, one behaviour.

import { el } from '../dom.js';

export const COPIED_MS = 1500;
export const FAILED_MS = 2500;

// text -> Promise<boolean>: the async Clipboard API where the page has it (a secure context), else the old execCommand path
// on a throwaway textarea (an http origin, an embedded webview). false = neither worked; never throws.
export async function copyToClipboard(text, { nav = globalThis.navigator, doc = globalThis.document } = {}) {
  const value = String(text ?? '');
  try {
    if (nav?.clipboard && typeof nav.clipboard.writeText === 'function') {
      await nav.clipboard.writeText(value);
      return true;
    }
  } catch { /* denied or blocked: try the fallback */ }
  return legacyCopy(value, doc);
}

function legacyCopy(value, doc) {
  if (!doc?.body || typeof doc.createElement !== 'function' || typeof doc.execCommand !== 'function') return false;
  const ta = doc.createElement('textarea');
  ta.value = value;
  ta.setAttribute('readonly', '');
  ta.setAttribute('aria-hidden', 'true');
  ta.className = 'code-copy-scratch'; // style.css: off-screen, no layout
  doc.body.appendChild(ta);
  try {
    ta.select?.();
    return doc.execCommand('copy') === true;
  } catch {
    return false;
  } finally {
    ta.remove?.();
  }
}

// The raw text of a code block: what the reader would select, never the highlighter's spans as markup. marked ends a fenced
// block's text with one newline that is not part of the code; it is left off, as every code host's own copy button does.
export const codeBlockText = (pre) => String(pre?.textContent ?? '').replace(/\n$/, '');

const LABEL = 'Copy';

// A real <button> (focusable, Enter / Space work). The visible text and the aria-label both change on the click, so a screen
// reader hears the result too; both go back after COPIED_MS (FAILED_MS on a failure). `copy` and `timers` are seams for tests.
export function codeCopyButton(getText, { copy = copyToClipboard, setTimer = setTimeout, clearTimer = clearTimeout } = {}) {
  const btn = el('button', { class: 'code-copy-btn', type: 'button', 'aria-label': 'Copy code to clipboard', title: 'Copy code' }, LABEL);
  let timer = null;
  const show = (state, text, aria, ms) => {
    btn.setAttribute('data-state', state);
    btn.textContent = text;
    btn.setAttribute('aria-label', aria);
    if (timer != null) clearTimer(timer);
    timer = setTimer(() => {
      timer = null;
      btn.removeAttribute('data-state');
      btn.textContent = LABEL;
      btn.setAttribute('aria-label', 'Copy code to clipboard');
    }, ms);
  };
  btn.addEventListener('click', async () => {
    let ok = false;
    try { ok = await copy(typeof getText === 'function' ? getText() : getText); } catch { ok = false; }
    if (ok) show('copied', 'Copied', 'Copied', COPIED_MS);
    else show('failed', 'Copy failed', 'Copy failed, select the text and copy it by hand', FAILED_MS);
  });
  return btn;
}

// <pre> -> the wrapper holding it and its button. A <pre> already wrapped comes back as its wrapper (idempotent).
export function wrapCodeBlock(pre, opts) {
  const parent = pre.parentNode;
  if (parent?.classList?.contains('code-copy-wrap')) return parent;
  const wrap = el('div', { class: 'code-copy-wrap' });
  if (parent) parent.insertBefore(wrap, pre);
  wrap.append(pre, codeCopyButton(() => codeBlockText(pre), opts));
  return wrap;
}

// Every <pre> under `root` (a rendered markdown container / fragment), once.
export function addCodeCopyButtons(root, opts) {
  root.querySelectorAll('pre').forEach((pre) => { wrapCodeBlock(pre, opts); });
}
