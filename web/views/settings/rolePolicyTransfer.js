// SPDX-License-Identifier: AGPL-3.0-or-later
// The Roles page's document and prompt-diff
// surface: Download policy / Download prompt, Import (a file -> the server's preview -> Apply pinned to the previewed
// revision), Apply a prompt diff (paste or file -> preview -> Apply), and the pending proposals list (Apply / Reject).
//
// Pure helpers live here (parsing, diff classification, refusal predicates, the download saver) so the page and the
// tests share one implementation. The panel builder draws the open transfer panel of one role card from the page's own
// state and handlers; it never fetches. Server data is untrusted: every string is a text node (no innerHTML), so a diff
// or a proposal rationale carrying markup is shown as written.

import { el, notice } from '../../dom.js';

export const IMPORT_FORMAT = 'kaarne.role-policy/1';

// A key a role document must never carry: the server refuses these anywhere in the
// document; the client names the first one before any request so the user sees why at once. Exact key names only, so
// a legitimate field such as contextThresholdTokens is never a false positive.
const CREDENTIAL_KEY = /^(api[-_]?key|apikey|token|access[-_]?token|secret|password|passwd|credentials?|credential[-_]?id|authorization|bearer)$/i;

// The first credential-looking key path in a document ("variants[0].apiKey"), or '' when none.
export function documentCredentialPath(value, path = '') {
  if (Array.isArray(value)) {
    for (let i = 0; i < value.length; i += 1) {
      const found = documentCredentialPath(value[i], `${path}[${i}]`);
      if (found) return found;
    }
    return '';
  }
  if (value && typeof value === 'object') {
    for (const [k, v] of Object.entries(value)) {
      const here = path ? `${path}.${k}` : k;
      if (CREDENTIAL_KEY.test(k)) return here;
      const found = documentCredentialPath(v, here);
      if (found) return found;
    }
  }
  return '';
}

// A file's text -> {ok:true, document} or {ok:false, message}. Refuses before any request: not JSON, a foreign format,
// no key, or a credential-looking key.
export function parseImportText(text) {
  let doc;
  try {
    doc = JSON.parse(String(text ?? ''));
  } catch (e) {
    return { ok: false, message: `The file is not JSON: ${e?.message || 'it cannot be read'}.` };
  }
  if (!doc || typeof doc !== 'object' || Array.isArray(doc) || doc.format !== IMPORT_FORMAT) {
    return { ok: false, message: `Not a ${IMPORT_FORMAT} document: its format must be "${IMPORT_FORMAT}".` };
  }
  if (typeof doc.key !== 'string' || !doc.key.trim()) {
    return { ok: false, message: 'The document names no role: its "key" is missing.' };
  }
  const secret = documentCredentialPath(doc);
  if (secret) {
    return { ok: false, message: `${secret} looks like a credential: a role document never carries one (a variant names its endpoint by endpointId only).` };
  }
  return { ok: true, document: doc };
}

// A unified diff, line by line: {kind: meta|hunk|add|del|ctx, text}. The text is kept verbatim.
export function diffLines(diff) {
  const raw = String(diff ?? '');
  if (!raw) return [];
  const lines = raw.split('\n');
  if (lines.length && lines[lines.length - 1] === '') lines.pop();
  return lines.map((text) => {
    let kind = 'ctx';
    if (text.startsWith('@@')) kind = 'hunk';
    else if (text.startsWith('+++') || text.startsWith('---') || text.startsWith('diff ') || text.startsWith('index ')) kind = 'meta';
    else if (text.startsWith('+')) kind = 'add';
    else if (text.startsWith('-')) kind = 'del';
    return { kind, text };
  });
}

// Who sees Import / Apply diff / Apply / Reject: an admin, or a principal whose /api/me entry
// for THIS workspace carries canMaintain -- the server's own per-workspace Maintainer floor for those routes (admin passes
// it too), so a Contributor or a Viewer sees the downloads and the proposals list only. canWrite (Contributor+) is NOT
// enough and is deliberately not consulted; a server that sends no canMaintain hides the controls. The routes still
// enforce the floor themselves; this only keeps the UI from offering what the server would refuse.
export function canApplyPolicies(me, workspace) {
  if (!me) return false;
  if (me.isAdmin === true) return true;
  return Array.isArray(me.workspaces) && me.workspaces.some((w) => w?.slug === workspace && w.canMaintain === true);
}

// A stale base: the server's 409 stale_revision (a save landed since the preview, or the diff names a moved revision).
export const staleRefusal = (e) => e?.status === 409 && e?.code === 'stale_revision';
// An unknown key on an import without create: the server's 404.
export const unknownKeyRefusal = (e) => e?.status === 404;

// A diff rendered as text nodes, one span per line (the colouring is a class, never markup from the diff).
export function diffView(diff) {
  const lines = diffLines(diff);
  if (!lines.length) return el('p', { class: 'muted small' }, 'no diff text');
  return el('pre', { class: 'st-diff mono', 'aria-label': 'Unified diff' },
    lines.map((l) => el('span', { class: `st-diff-${l.kind}` }, `${l.text}\n`)));
}

// The field changes of a preview: one row per changed field, before → after as text, shortened for the eye only.
const short = (v) => {
  const s = v == null ? '—' : String(v);
  return s.length > 160 ? `${s.slice(0, 160)} …` : s;
};
export function changeList(changes) {
  if (!Array.isArray(changes) || !changes.length) return el('p', { class: 'muted small' }, 'no field changes');
  return el('ul', { class: 'st-changes' }, changes.map((c) => el('li', {},
    el('code', {}, String(c.field)), ': ', el('span', { class: 'muted' }, short(c.before)), ' → ', el('span', {}, short(c.after)))));
}

// A proposal's base against the role's current revision, said in words.
export function proposalStateText(p) {
  return p.stale
    ? `stale — proposed against revision ${p.baseRevision}; the role is at revision ${p.currentRevision}`
    : `against revision ${p.baseRevision}`;
}

// A session author is the caller's own claim: said so unless the server marks it verified.
export const proposerText = (p) => (p.proposedBySession
  ? `session ${p.proposedBySession}${p.proposedBySessionVerified === true ? '' : ' (claimed, unverified)'}`
  : p.proposedByPrincipal != null ? `person ${p.proposedByPrincipal}` : 'unknown');

// Save text as a file: a Blob and a click on a transient link. Throws where the browser cannot (the page says so).
export function saveDownload(name, body, type = 'application/octet-stream') {
  if (typeof Blob === 'undefined' || typeof URL === 'undefined' || typeof URL.createObjectURL !== 'function') {
    throw new Error('This browser cannot save a file here.');
  }
  const url = URL.createObjectURL(new Blob([body], { type }));
  const link = document.createElement('a');
  link.href = url;
  link.download = name;
  document.body?.append?.(link);
  link.click();
  link.remove?.();
  setTimeout(() => URL.revokeObjectURL(url), 0);
}

// ---- the panel --------------------------------------------------------------------------------------------------------------
//
// t  = the page's state for this role: {mode: null|'import'|'diff'|'proposals', doc, docName, preview, unknownKey, create,
//      importError, notice, busy, diffText, diffPreview, diffError, proposals, proposalsError}
// h  = the page's handlers (each one redraws): close, pickImport(file), previewImport(create), applyImport(),
//      setDiff(text), pickDiff(file), previewDiff(text), applyDiff(), loadProposals(), applyProposal(id),
//      rejectProposal(id, note)
// canApply = the signed-in principal may apply (Maintainer+, or admin); a viewer sees the lists and downloads only.

// A refusal, verbatim (the server text); a stale base also gets its own re-preview affordance.
const failure = (err, again, label) => notice('critical', err.message, err.stale && again
  ? el('span', {}, ' ', el('button', { class: 'btn btn-small', type: 'button', 'aria-label': label, onclick: again }, 'Re-preview'))
  : null);

export function transferPanel({ key, t, canApply, h }) {
  const titles = { import: 'Import a role document', diff: 'Apply a prompt diff', proposals: 'Pending prompt proposals' };
  const head = el('div', { class: 'st-line' }, el('strong', {}, titles[t.mode] ?? ''),
    el('span', { class: 'st-line-end' }, el('button', { class: 'btn btn-small', type: 'button', 'aria-label': `Close panel: ${key}`, onclick: h.close }, 'Close')));
  let body;
  if (t.mode === 'import') body = importBody(key, t, canApply, h);
  else if (t.mode === 'diff') body = diffBody(key, t, canApply, h);
  else body = proposalsBody(key, t, canApply, h);
  return el('div', { class: 'inset st-transfer', dataset: { transfer: t.mode, policy: key } }, head, body);
}

function importBody(key, t, canApply, h) {
  const file = el('input', { type: 'file', accept: '.json,application/json', 'aria-label': `Import file: ${key}`, disabled: t.busy,
    onchange: (e) => h.pickImport(e.target?.files?.[0] ?? null) });
  const doc = t.doc;
  const p = t.preview;
  const children = [
    el('p', { class: 'field-help' }, `Pick a ${IMPORT_FORMAT} file (from Download policy, edited by hand or from a proposal). A preview comes first; nothing is written until you Apply.`),
    el('div', { class: 'row' }, file),
  ];
  if (doc) {
    const variants = Array.isArray(doc.variants) ? doc.variants.length : 0;
    children.push(el('p', { class: 'field-help' }, `${t.docName || 'document'} · role ${doc.key} at revision ${doc.revision ?? '?'} · ${variants} variant${variants === 1 ? '' : 's'}`));
  }
  if (t.importError) {
    children.push(failure(t.importError, () => h.previewImport(t.create), `Re-preview import: ${key}`));
  }
  if (t.unknownKey && doc) {
    children.push(notice('warning', `No role "${doc.key}" exists in this workspace. Creating it makes a new role from this document; its variants arrive as the file lists them. `,
      el('button', { class: 'btn btn-small btn-primary', type: 'button', 'aria-label': `Create role from file: ${key}`, disabled: t.busy,
        onclick: () => h.previewImport(true) }, `Create role "${doc.key}" from this file`)));
  }
  if (p) {
    const creating = p.exists === false;
    children.push(el('div', { class: 'st-preview', dataset: { preview: 'import' } },
      el('p', { class: 'field-help' }, creating
        ? `Preview: creates role ${p.key}.`
        : `Preview against revision ${p.currentRevision}: applying it is pinned to that revision (a save that lands first is refused and you preview again).`),
      el('h5', {}, 'Policy fields'), changeList(p.policyChanges),
      Array.isArray(p.variantChanges) && p.variantChanges.length
        ? el('div', {}, el('h5', {}, 'Variants'), el('ul', { class: 'st-changes' }, p.variantChanges.map((v) => el('li', {},
          el('code', {}, String(v.variantKey)), ` · ${v.action ?? 'update'}`, v.changes?.length ? ': ' : '', changeList(v.changes)))))
        : null,
      Array.isArray(p.untouchedVariants) && p.untouchedVariants.length
        ? el('p', { class: 'field-help' }, `Untouched variants: ${p.untouchedVariants.join(', ')}`) : null,
      el('h5', {}, 'Prompt diff'), p.promptDiff ? diffView(p.promptDiff) : el('p', { class: 'muted small' }, 'The prompt is unchanged.'),
      p.changed === false ? notice('info', 'No change: applying this document would write nothing.') : null,
      canApply && p.changed !== false
        ? el('div', { class: 'st-foot' }, el('button', { class: 'btn btn-small btn-primary', type: 'button', 'aria-label': `Apply import: ${key}`,
          disabled: t.busy, onclick: () => h.applyImport() }, creating ? 'Create role' : 'Apply import'))
        : null));
  }
  if (t.notice) children.push(notice('good', t.notice));
  return el('div', { class: 'st-transfer-body' }, ...children.filter(Boolean));
}

function diffBody(key, t, canApply, h) {
  const box = el('textarea', { rows: '8', 'aria-label': `Prompt diff: ${key}`, placeholder: `--- ${key}@<revision>.prompt\n+++ ${key}@<revision>.prompt\n@@ … @@`,
    disabled: t.busy, value: t.diffText ?? '', oninput: () => h.setDiff(box.value) });
  const file = el('input', { type: 'file', accept: '.diff,.patch,.txt', 'aria-label': `Diff file: ${key}`, disabled: t.busy,
    onchange: (e) => h.pickDiff(e.target?.files?.[0] ?? null) });
  const children = [
    el('p', { class: 'field-help' }, `A unified diff of the prompt. Its --- header names ${key}@<revision> (download the prompt to get it); the server applies it only against that revision.`),
    el('div', { class: 'row' }, box), el('div', { class: 'row' }, file),
    el('div', { class: 'st-foot' }, el('button', { class: 'btn btn-small', type: 'button', 'aria-label': `Preview diff: ${key}`, disabled: t.busy,
      onclick: () => h.previewDiff(box.value) }, 'Preview diff')),
  ];
  if (t.diffError) children.push(failure(t.diffError, () => h.previewDiff(t.diffText ?? ''), `Re-preview diff: ${key}`));
  const p = t.diffPreview;
  if (p) {
    children.push(el('div', { class: 'st-preview', dataset: { preview: 'diff' } },
      el('p', { class: 'field-help' }, `Preview against revision ${p.currentRevision ?? p.baseRevision}.`),
      p.changed === false
        ? notice('info', 'No change: the diff leaves the prompt as it is; there is nothing to apply.')
        : diffView(p.diff),
      canApply ? el('div', { class: 'st-foot' }, el('button', { class: 'btn btn-small btn-primary', type: 'button', 'aria-label': `Apply diff: ${key}`,
        disabled: t.busy || p.changed === false, onclick: () => h.applyDiff() }, 'Apply diff')) : null));
  }
  if (t.notice) children.push(notice('good', t.notice));
  return el('div', { class: 'st-transfer-body' }, ...children.filter(Boolean));
}

function proposalsBody(key, t, canApply, h) {
  const children = [el('p', { class: 'field-help' }, 'Agents can only propose a prompt change: it lands here, and nothing changes until someone with Maintainer access applies it.')];
  if (t.proposalsError) children.push(notice('critical', t.proposalsError));
  if (t.notice) children.push(notice('good', t.notice));
  if (!Array.isArray(t.proposals)) {
    children.push(el('p', { class: 'muted small' }, 'Loading…'));
  } else if (!t.proposals.length) {
    children.push(el('p', { class: 'muted small' }, 'No pending proposals.'));
  } else {
    for (const p of t.proposals) {
      const id = String(p.proposalId);
      const note = el('input', { type: 'text', placeholder: 'note for the rejection (optional)', 'aria-label': `Reject note ${id}: ${key}`, disabled: t.busy });
      children.push(el('div', { class: 'st-proposal', dataset: { proposal: id, stale: p.stale ? 'true' : 'false' } },
        el('div', { class: 'st-line' }, el('strong', {}, `Proposal ${id}`),
          el('span', { class: 'chip' }, p.status ?? 'pending'),
          p.stale ? el('span', { class: 'chip st-stale' }, 'stale') : null,
          el('span', { class: 'muted small' }, `${proposerText(p)} · ${p.createdAt ?? ''}`)),
        el('p', { class: 'field-help' }, proposalStateText(p),
          p.stale && canApply ? ' — it cannot be applied; reject it, or ask for a new proposal against the current revision.' : null),
        el('blockquote', { class: 'st-rationale' }, p.rationale ? String(p.rationale) : 'no rationale given'),
        diffView(p.diff),
        canApply ? el('div', { class: 'st-foot' },
          // A stale proposal (its base revision moved) cannot apply -- the server answers 409 stale_revision -- so Apply is
          // off and says why; Reject stays available.
          el('button', { class: 'btn btn-small btn-primary', type: 'button', 'aria-label': `Apply proposal ${id}: ${key}`,
            disabled: Boolean(t.busy || p.stale),
            title: p.stale ? 'Stale: the role moved past this proposal\'s base revision. Reject it, or ask for a new proposal against the current revision.' : undefined,
            onclick: () => h.applyProposal(id) }, 'Apply'),
          note,
          el('button', { class: 'btn btn-small', type: 'button', 'aria-label': `Reject proposal ${id}: ${key}`, disabled: t.busy,
            onclick: () => h.rejectProposal(id, note.value) }, 'Reject')) : null));
    }
  }
  return el('div', { class: 'st-transfer-body' }, ...children);
}
