// SPDX-License-Identifier: AGPL-3.0-or-later
// highlight.js is the reference engine for fenced code blocks in rendered
// markdown/transcripts. This is a DIFFERENT decision from the standing rule
// against a generic tokenizer for the file browser (the index is the
// highlighter: no regex guessing, no library) — that rule is scoped to
// INDEXED source files, where Kaarne's own AST-level symbol data can drive
// highlighting with zero guessing. A ```python fence embedded in a plan body
// or an agent transcript is not an indexed file — Kaarne has no symbol table
// for it — so this module does not extend or contradict that rule, it just
// doesn't apply to it.
//
// registerLanguage is called once, at module load, for exactly the
// languages verified (Python, C++, JavaScript, SQL, plain/no-language).
// Untagged fences and unregistered/misspelled language tags are left as plain
// escaped text rather than guessed at — auto-detect is optional and skipped.
import hljs from '../vendor/highlight.js';
import DOMPurify from '../vendor/dompurify.js';
import python from '../vendor/highlight-python.js';
import cpp from '../vendor/highlight-cpp.js';
import javascript from '../vendor/highlight-javascript.js';
import sql from '../vendor/highlight-sql.js';

hljs.registerLanguage('python', python);
hljs.registerLanguage('cpp', cpp);
hljs.registerLanguage('javascript', javascript);
hljs.registerLanguage('sql', sql);

// hljs.highlight() never re-parses markup — it walks the plain-text source
// itself and only ever emits `<span class="hljs-...">` around HTML-escaped
// text (highlight.js's own escapeHTML, same four entities DOMPurify's own
// text-node handling would produce). Even so, this is still "build an HTML
// string, then hand it to the DOM" — the same shape as the untrusted-input
// boundary markdown.js's toFragment() guards — so it gets its own narrow
// sanitize pass (span/class only) rather than being trusted on the strength
// of "the highlighter is well-behaved". This is deliberately a SEPARATE,
// narrower config from markdown.js's SANITIZE_CONFIG, not a widening of
// it — markdown.js's own allowlist (what agent-authored markdown can
// produce) is untouched by this file.
const CODE_SANITIZE_CONFIG = {
  ALLOWED_TAGS: ['span'],
  ALLOWED_ATTR: ['class'],
  RETURN_DOM_FRAGMENT: true,
};

// The primitive both this module's own block-highlighter AND render/diff.js
// ("riding render/highlight.js for syntax coloring of
// changed lines") share: plain source text in, a sanitized DOM fragment of
// `<span class="hljs-...">`-wrapped markup out — or null when `lang` is
// unregistered/omitted or highlighting itself throws, so every caller's
// fallback is "keep the plain text", never a blank block.
export function highlightText(source, lang) {
  if (!lang || !hljs.getLanguage(lang)) return null;
  let result;
  try {
    result = hljs.highlight(source, { language: lang, ignoreIllegals: true });
  } catch {
    return null; // agent-authored content is untrusted; never throw past this boundary
  }
  return DOMPurify.sanitize(result.value, CODE_SANITIZE_CONFIG);
}

function highlightOne(codeEl) {
  const langClass = [...codeEl.classList].find((c) => c.startsWith('language-'));
  if (!langClass) return; // no fence tag - leave the existing plain text alone
  const lang = langClass.slice('language-'.length);
  // textContent, not innerHTML: reads back the ORIGINAL characters (entities
  // decoded), so hljs tokenizes real source text, never re-parses HTML.
  const fragment = highlightText(codeEl.textContent, lang);
  if (!fragment) return;
  codeEl.replaceChildren(fragment);
  codeEl.classList.add('hljs');
}

// Called once per static render, and once per streaming flush (markdown.js
// re-parses its whole buffer every flush already, per that module's own
// documented tradeoff — this walks the same already-small set of <pre><code>
// elements each time, so it rides that tradeoff rather than adding a new
// one: O(code blocks so far), not O(everything on the page)).
export function highlightCodeBlocks(root) {
  root.querySelectorAll('pre > code[class*="language-"]').forEach(highlightOne);
}
