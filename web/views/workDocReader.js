// SPDX-License-Identifier: AGPL-3.0-or-later
// The Document section of the single-plan page: the plan's
// reasoning document, read on the page.
//
// ONE READER, NOT A SECOND ONE. This is the page's "Reasoning doc" card (rendered inline) given room:
// the same indexed file, read through the same route browse.js uses (GET /api/repos/:id/file?path=) and drawn by the same
// renderer (render/markdown.js: marked, then DOMPurify — the one sanitising boundary; nothing here builds markup from text).
// What is new around it:
//   - it loads when the section opens — ONE click, where the card needed a second one to unfold;
//   - an OUTLINE to jump by, from workDerive.docOutline (the ATX headings of the text, front matter and fenced code left out);
//   - wide tables scroll sideways inside their own box (.ppr-tblwrap), never the page;
//   - the reader starts IN ITS OWN BOX, about three quarters of the window
//     high, scrolling inside with the outline beside it; ONE button in the section's header unfolds it to FULL LENGTH and
//     back, remembered per browser (DOC_FULL_KEY); unfolded, the outline stays pinned beside the text (CSS: sticky).
//   - a plan whose doc path is not an indexed file keeps the state the page always had (the path, and why it cannot be read).
//
// HEADINGS AND THE OUTLINE. The whole text goes through the renderer in one piece, so what is drawn never depends on the
// outline being right. The outline is then tied to the drawn headings in order (bindHeadings: same level and the same
// words, else the next heading of that level): a heading the two disagree about (a "# line" inside a ~~~ fence, a setext
// heading) costs that one jump — its entry is drawn disabled — and nothing else.
//
// THE MOUNT POINT (for a richer document view; none of its features are drawn here). The reader draws the document
// through a VIEW: view({ mount, text, outline, file, plan }) -> void | { destroy() }.
//   mount    the element that holds the document itself (.ppr-docbody, carries DOC_MOUNT_ATTR): the box that scrolls, or the
//            full-length column. A view owns its children and nothing outside it.
//   text     the file's text as served; outline = workDerive.docOutline(text) ([{ level, text, id, line }]).
// The default is markdownView below. A block view replaces the body of the section by being handed in —
// documentSection({ view }) or section.setView(view) on a live section — and keeps the outline, the box and the
// full-length button working by marking each heading it draws with DOC_HEADING_ATTR = the outline entry's id.

import { api } from '../api.js';
import { el, replace, copyButton } from '../dom.js';
import { renderMarkdown } from '../render/markdown.js';
import { pref } from '../ui/prefs.js';
import { errorNotice } from '../ui/states.js';
import { viewLink } from '../ui/viewerLink.js'; // The one door to the content viewer
import { docOutline } from './workDerive.js';

export const DOC_FULL_KEY = 'kaarne.plan-doc.full-length.v1'; // '1' = unfolded to full length; per browser, every plan
export const DOC_MOUNT_ATTR = 'data-doc-mount';
export const DOC_HEADING_ATTR = 'data-doc-h';
export const OUTLINE_MAX_LEVEL = 3; // the outline lists #, ## and ###
export const OUTLINE_BESIDE_MIN_PX = 860; // a reader narrower than this stacks the outline above the text (style.css) and starts it folded

const str = (v) => (typeof v === 'string' ? v : v == null ? '' : String(v));
const one = (children, full, cls = '') => el('span', { class: `ppr-tx ${cls}`.trim(), 'data-one': '', title: str(full) }, children);

// The text without a leading front-matter block (--- … ---), by the rule docOutline skips it with. A block that never
// closes is not front matter: the text is returned whole.
export function stripFrontMatter(markdown) {
  const lines = str(markdown).replace(/\r/g, '').split('\n');
  if (lines[0] !== '---') return lines.join('\n');
  let i = 1;
  while (i < lines.length && lines[i] !== '---') i++;
  return i < lines.length ? lines.slice(i + 1).join('\n') : lines.join('\n');
}

// Every table of `root` gets its own sideways-scrolling box. The table node is moved, not rebuilt.
export function wrapTables(root) {
  for (const table of [...(root?.querySelectorAll?.('table') ?? [])]) {
    const parent = table.parentNode;
    if (!parent || parent.classList?.contains('ppr-tblwrap')) continue;
    const wrap = el('div', { class: 'ppr-tblwrap', tabindex: '0', role: 'region', 'aria-label': 'Table — scrolls sideways when it is wider than the text' });
    parent.insertBefore(wrap, table);
    wrap.append(table);
  }
  return root;
}

const words = (s) => str(s).toLowerCase().replace(/[^\p{L}\p{N}]+/gu, '');

// Ties the outline to the headings drawn under `root`, in order: an entry takes the first heading at or after the last
// one taken that has its level and its words; with no such heading, the first of its level. The heading gets
// DOC_HEADING_ATTR = the entry's id. Returns Map(entry id -> heading element); an entry with no heading is not in it.
export function bindHeadings(root, outline) {
  const heads = [...(root?.querySelectorAll?.('h1, h2, h3, h4') ?? [])];
  const bound = new Map();
  let from = 0;
  for (const entry of Array.isArray(outline) ? outline : []) {
    const tag = `H${entry.level}`;
    const want = words(entry.text);
    let hit = -1;
    let sameLevel = -1;
    for (let i = from; i < heads.length; i++) {
      if (heads[i].tagName !== tag) continue;
      if (sameLevel === -1) sameLevel = i;
      if (words(heads[i].textContent) === want) { hit = i; break; }
    }
    if (hit === -1) hit = sameLevel;
    if (hit === -1) continue;
    heads[hit].setAttribute(DOC_HEADING_ATTR, entry.id);
    bound.set(entry.id, heads[hit]);
    from = hit + 1;
  }
  return bound;
}

// The default view: the file through the page's own markdown renderer (front matter cut), its tables boxed, its headings
// tied to the outline. `render` is a test seam (the node tests have no HTML parser behind DOMPurify).
export function markdownView({ mount, text, outline, render = renderMarkdown }) {
  const body = render(stripFrontMatter(text));
  wrapTables(body);
  bindHeadings(body, outline);
  replace(mount, body);
}

const docOf = (plan) => (plan?.doc && plan.doc.repo_id != null && plan.doc.path ? plan.doc : null);
const pathOf = (plan) => str(plan?.doc_path ?? plan?.doc?.path);
const keyOf = (plan) => { const d = docOf(plan); return d ? `file:${d.repo_id}:${d.path}` : pathOf(plan) ? `path:${pathOf(plan)}` : 'none'; };
const readFile = (doc) => api.get(`/api/repos/${doc.repo_id}/file?path=${encodeURIComponent(doc.path)}`);

// A doc path that is not an indexed file: the state the page always had — the path, and why it cannot be read here.
function notIndexed(path) {
  return el('div', { class: 'surf ppr-docr ppr-docmiss' },
    el('div', { class: 'ppr-k' }, 'Document'),
    el('div', { class: 'ppr-docpath' },
      el('span', { class: 'chip chip-unresolved', title: 'not indexed' }, el('span', { class: 'chip-rel' }, 'doc'), one(el('span', { class: 'mono' }, path), path)),
      copyButton(path, 'Copy path')),
    el('p', {}, 'This path is not a file Kaarne has indexed, so it cannot be read here. Index the vault repo to render it inline.'));
}

// documentSection({ fetchFile?, render?, view?, store? }) -> the Document section of ONE page:
//   { fullButton, paint(body, plan), isFull(), setFull(bool), jump(outlineId), setView(view|null), mount, outline, destroy() }
//   fullButton  the ONE button for the section's header (panelHost def.actions): box <-> full length. Hidden until a
//               document is drawn.
//   paint(body, plan)  draws the plan's document into `body`. The reader is kept while the plan names the same file: a
//               repaint of the page neither reads the file again nor moves the reader's scroll.
//   fetchFile(doc) / render(markdown) / store ({ get, set }) are test seams; view is the mount point described above.
export function documentSection({ fetchFile = readFile, render = renderMarkdown, view = null, store = pref(DOC_FULL_KEY) } = {}) {
  let full = store.get() === '1';
  let reader = null;
  const defaultView = (args) => markdownView({ ...args, render });
  let currentView = typeof view === 'function' ? view : defaultView;

  const fullButton = el('button', { class: 'ppr-btn ppr-doc-full', type: 'button', 'aria-pressed': String(full) }, 'Full length');
  fullButton.hidden = true;
  const paintButton = () => {
    fullButton.setAttribute('aria-pressed', String(full));
    fullButton.setAttribute('title', full
      ? 'The document is unfolded to its full length — press to read it in its own box again (three quarters of the window, scrolling inside)'
      : 'Unfold the document to its full length (it now scrolls inside its own box)');
  };
  function setFull(next) {
    full = next === true;
    store.set(full ? '1' : '0');
    paintButton();
    reader?.applyFull();
  }
  fullButton.addEventListener('click', (e) => { e.stopPropagation?.(); setFull(!full); });
  paintButton();

  function build(plan, key) {
    const doc = docOf(plan);
    const path = pathOf(plan);
    if (!doc) {
      fullButton.hidden = true;
      return { key, element: path ? notIndexed(path) : el('p', { class: 'muted' }, 'no doc — quick plans need none'), mount: null, outline: [], loaded: false, jump: () => false, applyFull() {}, redraw() {}, destroy() {} };
    }
    const mount = el('div', { class: 'ppr-docbody', [DOC_MOUNT_ATTR]: '', tabindex: '0', role: 'region', 'aria-label': 'Document text' });
    const meta = el('span', { class: 'ppr-muted ppr-small ppr-nw' });
    const count = el('span', { class: 'ppr-n' });
    const nav = el('nav', { 'aria-label': 'Document sections' });
    const outlineBox = el('details', { class: 'ppr-outline' }, el('summary', {}, 'Sections ', count), nav);
    outlineBox.open = true;
    const frame = el('div', { class: 'ppr-doc' }, outlineBox, mount);
    frame.hidden = true;
    const status = el('div', { class: 'ppr-docstate' });
    const element = el('div', { class: 'surf ppr-docr' },
      el('div', { class: 'ppr-docbar' },
        // The path is the door to the content viewer (the file as a repo file, rendered, with its relative links);
        // the file view stays the button at the end of the bar
        one(viewLink({ kind: 'repo', repoId: doc.repo_id, repoPath: doc.path }, el('span', { class: 'mono' }, path), { className: 'ppr-docview', title: `View ${path} in the viewer` })
          ?? el('span', { class: 'mono' }, path), path, 'ppr-docpath'),
        meta,
        el('span', { class: 'ppr-sp' }),
        el('a', { class: 'ppr-btn', href: `#/repos/${encodeURIComponent(doc.repo_id)}/browse?path=${encodeURIComponent(doc.path)}`, title: 'Open this file in the file view' }, 'Open in the file view')),
      status,
      frame);
    const self = { key, element, mount, outline: [], loaded: false };
    let gone = false;
    let got = null; // { file, text, outline } once the file is read
    let handle = null;
    let sized = false;

    const targetOf = (id) => mount.querySelector(`[${DOC_HEADING_ATTR}="${id}"]`);
    // In its box the reader scrolls the box (the page stays where it is); at full length the page scrolls to the heading.
    self.jump = (id) => {
      const target = targetOf(id);
      if (!target) return false;
      if (full) {
        target.scrollIntoView?.({ block: 'start', behavior: 'smooth' });
      } else {
        const top = Math.max(0, target.getBoundingClientRect().top - mount.getBoundingClientRect().top + (mount.scrollTop || 0) - 6);
        if (typeof mount.scrollTo === 'function') mount.scrollTo({ top, behavior: 'smooth' });
        else mount.scrollTop = top;
      }
      return true;
    };
    self.applyFull = () => { element.classList.toggle('ppr-docr-full', full); };
    self.redraw = () => {
      if (!got) return;
      try { handle?.destroy?.(); } catch { /* a view's own teardown must not stop the next draw */ }
      handle = currentView({ mount, text: got.text, outline: got.outline, file: got.file, plan }) ?? null;
      const listed = got.outline.filter((o) => o.level <= OUTLINE_MAX_LEVEL);
      replace(nav, listed.map((o) => {
        const target = targetOf(o.id);
        const label = str(target?.textContent).trim() || o.text;
        return el('button', {
          class: `ppr-oln ppr-ol${o.level}`, type: 'button', 'data-doc': o.id, disabled: !target,
          title: target ? null : 'This heading could not be found in the drawn document', onclick: () => self.jump(o.id),
        }, one(label, label));
      }));
      replace(count, String(got.outline.length));
      const bytes = Number(got.file?.byteLen);
      replace(meta, `${Number.isFinite(bytes) && bytes > 0 ? `${Math.max(1, Math.round(bytes / 1024))} KB · ` : ''}${got.outline.length} section${got.outline.length === 1 ? '' : 's'}`);
      outlineBox.hidden = listed.length === 0; // a text with no heading has no outline: the text takes the whole width
      element.classList.toggle('ppr-docr-flat', listed.length === 0);
      self.outline = got.outline;
    };
    async function load() {
      frame.hidden = true;
      replace(status, el('p', { class: 'ppr-muted' }, 'Loading the document…'));
      try {
        const file = await fetchFile(doc);
        if (gone) return;
        const text = str(file?.content);
        got = { file, text, outline: docOutline(text) };
        self.redraw();
        replace(status);
        frame.hidden = false;
        self.loaded = true;
        if (reader === self) fullButton.hidden = false;
        // a narrow reader stacks the outline above the text: it starts folded there (once; after that it is the reader's to fold)
        const width = sized ? 0 : Number(element.getBoundingClientRect?.().width) || 0;
        sized = true;
        if (width > 0 && width < OUTLINE_BESIDE_MIN_PX) outlineBox.open = false;
      } catch (e) {
        if (gone) return;
        self.loaded = false;
        if (reader === self) fullButton.hidden = true;
        replace(status, errorNotice(e), el('button', { class: 'ppr-btn', type: 'button', onclick: load }, 'Try again'));
      }
    }
    self.destroy = () => {
      gone = true;
      try { handle?.destroy?.(); } catch { /* as above */ }
      handle = null;
    };
    self.applyFull();
    self.load = load;
    return self;
  }

  function paint(body, plan) {
    const key = keyOf(plan);
    if (!reader || reader.key !== key) {
      reader?.destroy();
      reader = build(plan, key);
      reader.load?.();
    }
    // the same node stays where it is: taking it out and putting it back would lose the box's scroll position
    if (body.childNodes.length !== 1 || body.firstChild !== reader.element) replace(body, reader.element);
  }

  return {
    fullButton,
    paint,
    isFull: () => full,
    setFull,
    jump: (id) => reader?.jump(id) ?? false,
    setView(next) {
      currentView = typeof next === 'function' ? next : defaultView;
      reader?.redraw();
    },
    get mount() { return reader?.mount ?? null; },
    get outline() { return reader?.outline ?? []; },
    destroy() { reader?.destroy(); reader = null; },
  };
}
