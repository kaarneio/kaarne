// SPDX-License-Identifier: AGPL-3.0-or-later
// WIKILINKS: `[[links]]` and picture embeds in a vault note.
//
// OPT-IN. renderMarkdown (render/markdown.js) runs this pass only when its caller hands in a resolver (`wikilinks`): the
// content viewer and the documents page do, every other surface (plans, questions, transcripts) renders `[[x]]` as the
// literal text it always was. Nothing here widens the sanitiser: the pass walks the SANITISED fragment and builds its
// own anchors / images with the DOM, the allow-list (render/markdown.js ALLOWED_TAGS / ALLOWED_ATTR) is untouched and so
// is the page CSP (a picture is a `blob:` object URL, which `img-src` already names).
//
// Forms (Obsidian's):
//   [[Name]]  [[Name#Heading]]  [[Name|label]]   a link to the note in the viewer (the heading is only part of the label:
//                                                 the viewer has no anchors yet)
//   ![[picture.png]]  ![[picture.png|alt]]       the picture, fetched with the token as a blob
//   ![](picture.png)                             a RELATIVE picture src is the same thing (a scheme, `//` or `/` src is
//                                                 left exactly as the sanitiser made it)
//   ![[Note]]                                    a LINK to the note, never its text embedded
// Where a name points is the daemon's answer (POST /api/content/resolve): found | ambiguous | none. Ambiguous and none
// are plain text (a <span>, the original `[[...]]` kept) with the reason in its title; a name still being asked is plain
// text for now and the pass reports it as `pending` so the caller redraws once the answer is in.
//
// Pure logic first (parseWikiLink / relativePictureTarget), then the DOM pass, then the resolver (one batched call).

// ---- parsing ----------------------------------------------------------------

// `[[Name]]`, `[[Name#Heading]]`, `[[Name|label]]`, `[[Name#Heading|label]]`; a leading `!` makes it an embed.
export const WIKI_PATTERN = '(!?)\\[\\[([^\\[\\]|#\\n]+)(?:#([^\\[\\]|\\n]*))?(?:\\|([^\\[\\]\\n]*))?\\]\\]';
const newWikiRe = () => new RegExp(WIKI_PATTERN, 'g');

// "[[Name#H|label]]" source text -> { embed, target, heading, label, raw }, or null when it is not one whole link.
export function parseWikiLink(raw) {
  const m = new RegExp(`^${WIKI_PATTERN}$`).exec(String(raw ?? ''));
  return m ? fromMatch(m) : null;
}
function fromMatch(m) {
  const target = m[2].trim().replace(/\\/g, '/');
  if (!target) return null;
  return { embed: m[1] === '!', target, heading: m[3] != null && m[3].trim() ? m[3].trim() : null, label: m[4] != null && m[4].trim() ? m[4].trim() : null, raw: m[0] };
}

const SCHEME_RE = /^[a-z][a-z0-9+.-]*:/i;
const PICTURE_EXT = /\.(png|jpe?g|gif|webp|svg)$/i;
export const isPicturePath = (path) => PICTURE_EXT.test(String(path ?? ''));

// An <img src> -> the target to resolve, or null when the src is not a relative file path (a URL, a data: URI, an absolute
// or protocol-relative path: those stay exactly as the sanitiser left them).
export function relativePictureTarget(src) {
  let s = String(src ?? '').trim();
  if (!s || s.startsWith('/') || s.startsWith('#') || s.startsWith('\\') || SCHEME_RE.test(s)) return null;
  const cut = s.search(/[?#]/);
  if (cut !== -1) s = s.slice(0, cut);
  try { s = decodeURIComponent(s); } catch { /* keep it spelled as written */ }
  s = s.replace(/\\/g, '/').replace(/^(\.\/)+/, '');
  return s || null;
}

// ---- the DOM pass -------------------------------------------------------------

const SKIP = new Set(['CODE', 'PRE', 'A', 'SCRIPT', 'STYLE', 'TEXTAREA']);

function collect(root) {
  const items = [];
  (function walk(node) {
    for (const child of [...(node.childNodes ?? [])]) {
      if (child.nodeType === 3) {
        const text = String(child.textContent ?? '');
        if (!text.includes('[[')) continue;
        const re = newWikiRe();
        const found = [];
        for (let m = re.exec(text); m; m = re.exec(text)) {
          const link = fromMatch(m);
          if (link) found.push({ link, at: m.index, end: m.index + m[0].length });
        }
        if (found.length) items.push({ kind: 'text', node: child, text, found });
      } else if (child.nodeType === 1) {
        if (child.tagName === 'IMG') {
          const target = relativePictureTarget(child.getAttribute('src'));
          if (target) items.push({ kind: 'img', node: child, target });
        } else if (!SKIP.has(child.tagName)) walk(child);
      }
    }
  })(root);
  return items;
}

const REASON = {
  ambiguous: (target, candidates) => `Ambiguous: "${target}" matches ${candidates.join(', ')}. Write the folder too ([[folder/${target}]]).`,
  none: (target) => `No file called "${target}" was found here.`,
  failed: () => 'This link could not be checked just now.',
  pending: () => 'Looking this link up…',
};
export function reasonFor(target, answer) {
  if (!answer) return REASON.pending();
  if (answer.status === 'ambiguous') return REASON.ambiguous(target, answer.candidates ?? []);
  if (answer.status === 'none') return REASON.none(target);
  return REASON.failed();
}

// resolver: { lookup(target) -> answer | undefined, request(targets) -> Promise, href(path) -> string | null,
//             picture(path) -> Promise<string> (an object URL) }
// -> { pending: Promise | null }: a Promise when some target was not answered yet (the caller redraws when it settles).
export function applyWikilinks(root, resolver) {
  const items = collect(root);
  if (!items.length) return { pending: null };
  const targets = new Set();
  for (const it of items) {
    if (it.kind === 'img') targets.add(it.target);
    else for (const f of it.found) targets.add(f.link.target);
  }
  const unknown = [...targets].filter((t) => resolver.lookup(t) === undefined);
  const pending = unknown.length ? resolver.request(unknown) : null;
  const doc = root.ownerDocument ?? globalThis.document;

  const span = (text, title) => {
    const s = doc.createElement('span');
    s.className = 'wikilink-unresolved';
    s.style.textDecoration = 'underline dotted'; // no stylesheet rule is touched by this task: the DOM's own style property
    s.setAttribute('title', title);
    s.appendChild(doc.createTextNode(text));
    return s;
  };
  const anchor = (answer, label) => {
    const href = resolver.href(answer.path);
    if (!href) return null;
    const a = doc.createElement('a');
    a.className = 'wikilink';
    a.setAttribute('href', href);
    a.setAttribute('title', `Open ${answer.path.split('/').pop()} in the viewer`);
    a.appendChild(doc.createTextNode(label));
    return a;
  };
  const picture = (answer, alt) => {
    const img = doc.createElement('img');
    img.className = 'wikilink-pic';
    img.style.maxWidth = '100%';
    img.setAttribute('alt', alt);
    img.setAttribute('title', alt);
    Promise.resolve().then(() => resolver.picture(answer.path)).then(
      (url) => img.setAttribute('src', url),
      () => img.setAttribute('title', `The picture ${answer.path} could not be loaded.`),
    );
    return img;
  };

  for (const it of items) {
    if (it.kind === 'img') {
      const answer = resolver.lookup(it.target);
      const alt = it.node.getAttribute('alt') ?? '';
      let repl;
      if (answer?.status === 'found') repl = isPicturePath(answer.path) ? picture(answer, alt) : anchor(answer, alt || it.target);
      repl ??= span(alt || `![](${it.target})`, reasonFor(it.target, answer));
      it.node.parentNode.replaceChild(repl, it.node);
      continue;
    }
    const parent = it.node.parentNode;
    let last = 0;
    const parts = [];
    for (const { link, at, end } of it.found) {
      if (at > last) parts.push(doc.createTextNode(it.text.slice(last, at)));
      const answer = resolver.lookup(link.target);
      let repl = null;
      if (answer?.status === 'found') {
        const shown = link.label ?? (link.heading ? `${link.target} > ${link.heading}` : link.target);
        if (link.embed && isPicturePath(answer.path)) repl = picture(answer, link.label && !/^\d+(x\d+)?$/.test(link.label) ? link.label : link.target);
        else repl = anchor(answer, shown); // ![[Note]]: a link to the note, never its text
      }
      parts.push(repl ?? span(link.raw, reasonFor(link.target, answer)));
      last = end;
    }
    if (last < it.text.length) parts.push(doc.createTextNode(it.text.slice(last)));
    for (const p of parts) parent.insertBefore(p, it.node);
    parent.removeChild(it.node);
  }
  return { pending };
}

// ---- the resolver -------------------------------------------------------------

// One per document shown. `resolveTargets(from, targets)` is POST /api/content/resolve (-> { results: [...] });
// `hrefFor(path)` the viewer link for an absolute path; `pictureUrl(path)` an object URL of the file's bytes (the caller owns
// and revokes it). A failed call answers every target of the batch `failed` (plain text with a reason), once.
const BATCH = 64; // the route's own cap on targets per call

export function createWikiResolver({ from, resolveTargets, hrefFor, pictureUrl }) {
  const answers = new Map(); // target -> { status, ... }
  const asking = new Map(); // target -> Promise
  const pictures = new Map(); // path -> Promise<string>

  function request(targets) {
    const fresh = [...new Set(targets)].filter((t) => !answers.has(t) && !asking.has(t));
    const waits = targets.map((t) => asking.get(t)).filter(Boolean);
    for (let i = 0; i < fresh.length; i += BATCH) {
      const chunk = fresh.slice(i, i + BATCH);
      const p = Promise.resolve().then(() => resolveTargets(from, chunk)).then((res) => {
        const rows = new Map((Array.isArray(res?.results) ? res.results : []).map((r) => [r.target, r]));
        for (const t of chunk) answers.set(t, rows.get(t) ?? { status: 'failed' });
      }, () => { for (const t of chunk) answers.set(t, { status: 'failed' }); }).then(() => { for (const t of chunk) asking.delete(t); });
      for (const t of chunk) asking.set(t, p);
      waits.push(p);
    }
    return Promise.all(waits).then(() => undefined);
  }
  return {
    lookup: (target) => answers.get(target),
    request,
    href: (path) => hrefFor(path),
    picture(path) {
      if (!pictures.has(path)) pictures.set(path, Promise.resolve().then(() => pictureUrl(path)));
      return pictures.get(path);
    },
  };
}
