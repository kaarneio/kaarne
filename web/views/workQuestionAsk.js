// SPDX-License-Identifier: AGPL-3.0-or-later
// The "New question" form: a person poses a question from the dashboard,
// with pictures. Drawn in the NEW question look (the opened card of
// workQuestionCard.js). The route is POST /api/work/questions
// { plan | workspace, title, body?, options?[{label, body?, recommended?}], priority?, attachments?[{mediaType, data, name?}] }; it answers the
// created row (the shape GET /api/work/questions lists) plus `droppedAttachments`.
//
// ONE entry, two hosts: the Questions section of a plan page (the plan is fixed) and the Questions board (a plan, or "to the team", picked
// in the form; a workspace too under the All scope). askEntry() returns the "New question" button and the slot the form opens in, or null
// when the reader may not ask anywhere shown (a Viewer: the route's Contributor floor, the same rule as canWriteGoal) — a read-only role is
// never shown a button that can only answer 403. The caller builds the entry ONCE and puts the same node into every repaint, so a half-typed
// question survives a repaint of the section.
//
// Pictures are createImageAttachments' (attach, paste, drop — the ruling box's own pipeline): 6 files, 5 MB each, a refusal said in words
// before anything is uploaded. A failed send keeps the text, the options and the pictures; a picture the server dropped is named
// (attachmentsView.droppedNote) and its line is on the question's body.

import { api, friendlyMessage } from '../api.js';
import { el, replace, notice, PRIORITY_LABELS } from '../dom.js';
import { notify } from '../ui/notices.js';
import { createImageAttachments, MAX_IMAGES, MAX_IMAGE_BYTES } from './imageAttachments.js';
import { droppedNote, formatBytes } from './attachmentsView.js';

export const ASK_PATH = '/api/work/questions';
export const LOOSE_LABEL = 'To the team (no plan)';
const CLOSED_PLAN = new Set(['done', 'superseded', 'abandoned']);
let seq = 0;

// May the reader pose a question in this workspace? The route's floor is Contributor: an admin, or a member who can write (the dashboard's
// two rungs are viewer / member). A page with no `me` yet is not refused here (the route answers for itself), as canWriteGoal.
export function canAskIn(ctx, workspaceId) {
  const me = ctx?.state?.me;
  if (!me) return true;
  if (me.isAdmin) return true;
  return Boolean(me.workspaces?.find((w) => w.slug === workspaceId)?.canWrite);
}

// The wire body of the form, or the one sentence that says what is missing. Pure (a test seam):
//   fields = { plan, workspace, title, body, options: [{label, body, recommended}], priority, images }
export function askBody(fields) {
  const title = String(fields.title ?? '').trim();
  if (!title) return { error: 'A question needs a title.', focus: 'title' };
  const options = [];
  let n = 0;
  for (const o of fields.options ?? []) {
    n += 1;
    const label = String(o.label ?? '').trim();
    const text = String(o.body ?? '').trim();
    if (!label && !text) continue; // an empty row is simply not sent
    if (!label) return { error: `Option ${n} has details but no label.`, focus: `option-${n}` };
    options.push({ label, ...(text ? { body: text } : {}), ...(o.recommended ? { recommended: true } : {}) });
  }
  const body = { title };
  if (fields.plan) body.plan = fields.plan; // the plan fixes the workspace
  else body.workspace = fields.workspace;
  const text = String(fields.body ?? '').trim();
  if (text) body.body = text;
  if (options.length) body.options = options;
  if (Number.isInteger(fields.priority)) body.priority = fields.priority;
  if (fields.images?.length) body.attachments = fields.images;
  return { body };
}

const base64Bytes = (data) => {
  const s = String(data ?? '');
  return Math.max(0, Math.floor((s.length * 3) / 4) - (s.endsWith('==') ? 2 : s.endsWith('=') ? 1 : 0));
};

// scopes() -> [{ workspace: slug, label, plans: [{ plan_id, title, status? }] }]; read when the form opens, so a plan added meanwhile is there.
// fixedPlan (a plan id): the plan page's — the plan field shows it and cannot change it.
function askForm({ scopes, fixedPlan = null, onSent, onCancel }) {
  const uid = `qask-${++seq}`;
  const list = scopes();
  const msg = el('div', { class: 'qi-ask-msg', role: 'status' });
  const images = createImageAttachments({ message: msg });

  // ---- scope: workspace (only under the All scope), plan ------------------------------------------------------------------------------------
  const workspaceSel = list.length > 1
    ? el('select', { id: `${uid}-ws`, class: 'qi-ask-in', 'aria-label': 'Workspace of the question' },
      list.map((s) => el('option', { value: s.workspace }, s.label || s.workspace)))
    : null;
  const planSel = el('select', { id: `${uid}-plan`, class: 'qi-ask-in', 'aria-label': 'Plan the question is about' });
  const scopeOf = () => list.find((s) => s.workspace === (workspaceSel?.value ?? list[0]?.workspace)) ?? list[0];
  function fillPlans() {
    const s = scopeOf();
    const plans = (s?.plans ?? []).filter((p) => (fixedPlan ? p.plan_id === fixedPlan : !CLOSED_PLAN.has(p.status)));
    const options = [];
    if (!fixedPlan) options.push(el('option', { value: '' }, LOOSE_LABEL));
    for (const p of plans) options.push(el('option', { value: p.plan_id }, p.title || p.plan_id));
    replace(planSel, options);
    if (fixedPlan) { planSel.value = fixedPlan; planSel.disabled = true; planSel.title = 'The question is posed on this plan.'; }
  }
  fillPlans();
  workspaceSel?.addEventListener('change', fillPlans);

  // ---- text ---------------------------------------------------------------------------------------------------------------------------------
  const titleIn = el('textarea', {
    id: `${uid}-title`, class: 'qi-ask-in', rows: '2', placeholder: 'What do you need ruled? One sentence.', required: true,
    'aria-required': 'true', 'aria-label': 'Question title',
  });
  const bodyIn = el('textarea', {
    id: `${uid}-body`, class: 'qi-ask-in', rows: '4', placeholder: 'What the reader needs to know to rule — the facts, what each answer changes. Markdown is fine.',
    'aria-label': 'Question details',
  });

  // ---- images: the drop zone, the strip, the sum --------------------------------------------------------------------------------------------
  images.attachBtn.className = 'ppr-btn';
  images.attachBtn.textContent = 'browse…';
  images.attachBtn.setAttribute('aria-label', 'Browse for images to attach to the question');
  images.attachBtn.title = `Attach images — up to ${MAX_IMAGES}, ${MAX_IMAGE_BYTES / (1024 * 1024)} MB each. Or paste one into the form, or drop it here.`;
  images.fileInput.setAttribute('aria-hidden', 'true'); // the button is the control; the hidden input only opens the picker
  images.strip.setAttribute('role', 'group');
  images.strip.setAttribute('aria-label', 'Images attached to the question');
  const sum = el('span', { class: 'ppr-muted ppr-small qi-ask-sum', 'aria-live': 'polite' });
  const paintSum = () => {
    const sent = images.images();
    sum.textContent = sent.length
      ? `${sent.length} image${sent.length === 1 ? '' : 's'} · ${formatBytes(sent.reduce((n, a) => n + base64Bytes(a.data), 0))} together`
      : '';
  };
  const drop = el('div', { class: 'qi-drop', role: 'group', 'aria-label': 'Images: drop them here, paste, or browse' },
    el('b', {}, 'Drop images here'), ', paste, or ', images.attachBtn,
    el('span', { class: 'qi-drop-limits' }, ` · PNG, JPEG, GIF, WebP · up to ${MAX_IMAGES} images · ${MAX_IMAGE_BYTES / (1024 * 1024)} MB each`));
  // the strip has no change event of its own: it is watched where the platform can, and read again at every send
  if (typeof MutationObserver === 'function') new MutationObserver(paintSum).observe(images.strip, { childList: true });

  // ---- options: add / remove, one may be recommended ----------------------------------------------------------------------------------------
  const rows = []; // { node, label, body, rec: boolean, recBtn, removeBtn }
  const optionsHost = el('div', { class: 'qi-opts' });
  function renumber() {
    rows.forEach((r, i) => {
      const n = i + 1;
      r.label.setAttribute('aria-label', `Option ${n} label`);
      r.body.setAttribute('aria-label', `Option ${n} details`);
      r.removeBtn.setAttribute('aria-label', `Remove option ${n}`);
      r.recBtn.setAttribute('aria-label', r.rec ? `Option ${n} is recommended — click to clear` : `Recommend option ${n}`);
      r.node.setAttribute('aria-label', `Option ${n}`);
      r.label.id = `${uid}-option-${n}`;
    });
  }
  function paintRec(r) {
    r.recBtn.setAttribute('aria-pressed', String(r.rec));
    r.recBtn.textContent = r.rec ? 'recommended' : 'recommend';
    r.recBtn.className = `qi-rec${r.rec ? ' on' : ''}`;
  }
  function addOption(focus = true) {
    const r = { rec: false };
    r.label = el('input', { type: 'text', class: 'qi-ask-in qi-opt-label', placeholder: 'A — short label' });
    r.body = el('input', { type: 'text', class: 'qi-ask-in qi-opt-body', placeholder: 'What this answer means (optional)' });
    r.recBtn = el('button', { type: 'button', 'aria-pressed': 'false', onclick: () => {
      const on = !r.rec;
      for (const o of rows) { o.rec = false; paintRec(o); } // one may be recommended
      r.rec = on;
      paintRec(r);
      renumber(); // every row's button names whether it is the recommended one
    } });
    r.removeBtn = el('button', { type: 'button', class: 'qi-opt-x', title: 'Remove this option', onclick: () => {
      rows.splice(rows.indexOf(r), 1);
      r.node.remove();
      renumber();
    } }, '×');
    r.node = el('div', { class: 'qi-opt', role: 'group' }, r.label, r.body, r.recBtn, r.removeBtn);
    rows.push(r);
    paintRec(r);
    optionsHost.append(r.node);
    renumber();
    if (focus) r.label.focus?.();
  }
  const addBtn = el('button', { class: 'ppr-btn qi-add', type: 'button', 'aria-label': 'Add an option', onclick: () => addOption() }, '+ option');

  // ---- priority ------------------------------------------------------------------------------------------------------------------------------
  const prioSel = el('select', { id: `${uid}-prio`, class: 'qi-ask-in qi-prio', 'aria-label': 'Priority of the question' },
    PRIORITY_LABELS.map((label, i) => el('option', { value: String(i) }, label)));
  prioSel.value = '1';

  // ---- send ----------------------------------------------------------------------------------------------------------------------------------
  let sending = false;
  const askBtn = el('button', { class: 'ppr-btn ppr-primary', type: 'button', 'aria-label': 'Ask the question', onclick: () => send() }, 'Ask');
  const cancelBtn = el('button', { class: 'ppr-btn', type: 'button', 'aria-label': 'Cancel — discard this question', onclick: () => onCancel?.() }, 'Cancel');

  async function send() {
    if (sending) return;
    replace(msg);
    paintSum();
    const s = scopeOf();
    const built = askBody({
      plan: planSel.value || null,
      workspace: s?.workspace,
      title: titleIn.value,
      body: bodyIn.value,
      options: rows.map((r) => ({ label: r.label.value, body: r.body.value, recommended: r.rec })),
      priority: Number(prioSel.value),
      images: images.images(),
    });
    if (built.error) {
      replace(msg, notice('warning', built.error));
      (built.focus === 'title' ? titleIn : document.getElementById?.(`${uid}-${built.focus}`))?.focus?.();
      return;
    }
    sending = true;
    askBtn.disabled = true;
    askBtn.textContent = 'Asking…';
    let created;
    try {
      created = await api.post(ASK_PATH, built.body);
    } catch (e) {
      // a failed send keeps everything: the text, the options and the pictures stay as they are
      replace(msg, notice('critical', `${friendlyMessage(e)} Your question and its images are kept — try again.`));
      return;
    } finally {
      sending = false;
      askBtn.disabled = false;
      askBtn.textContent = 'Ask';
    }
    const { droppedAttachments, ...row } = created ?? {};
    const lost = droppedNote({ droppedAttachments });
    notify('Question asked.', { variant: 'success', id: 'question-asked' });
    if (lost) notify(lost, { variant: 'warning', id: 'question-dropped' }); // the form closes: a toast outlives it
    onSent?.(row, { dropped: lost });
  }

  // ---- the form ------------------------------------------------------------------------------------------------------------------------------
  const field = (label, forId, ...content) => [el('label', { class: 'ppr-k qi-ask-k', for: forId }, label), el('div', { class: 'qi-ask-f' }, ...content)];
  const form = el('form', { class: 'ppr-open qi-ask-card', 'aria-label': 'New question', novalidate: true },
    el('div', { class: 'qi-ask-head' }, el('b', {}, 'New question'), el('span', { class: 'ppr-muted ppr-small' }, 'a person asks from the dashboard — agents are asked by the same card')),
    el('div', { class: 'qi-ask-grid' },
      ...(workspaceSel ? field('Workspace', `${uid}-ws`, workspaceSel) : []),
      ...field('Plan', `${uid}-plan`, planSel),
      ...field('Question', `${uid}-title`, titleIn),
      ...field('Details', `${uid}-body`, bodyIn),
      el('span', { class: 'ppr-k qi-ask-k', id: `${uid}-imgs-k` }, 'Images'),
      el('div', { class: 'qi-ask-f qi-attach' }, drop, images.strip, images.fileInput),
      el('span', { class: 'ppr-k qi-ask-k', id: `${uid}-opts-k` }, 'Options'),
      el('div', { class: 'qi-ask-f' }, optionsHost, addBtn, el('span', { class: 'ppr-muted ppr-small qi-ask-hint' }, ' optional — leave it empty for a question answered in words')),
      ...field('Priority', `${uid}-prio`, prioSel),
      el('span', { class: 'qi-ask-k' }),
      el('div', { class: 'qi-ask-f qi-ask-actions' }, askBtn, cancelBtn, sum)),
    msg);
  form.addEventListener('submit', (ev) => { ev.preventDefault(); send(); });
  // a picture pasted anywhere in the form (the title, the details) lands in the strip; a text paste is untouched
  form.addEventListener('paste', images.onPaste);
  // a file dragged anywhere over the form is taken; the drop zone lights while it is over
  const unbind = images.bindDrop(form, { mark: drop });

  return { node: form, focus: () => titleIn.focus?.(), destroy: unbind, images, refresh: paintSum };
}

// askEntry({ ctx, scopes, fixedPlan?, onCreated, onToggle? }) -> { button, slot, node, open, close, isOpen, form } | null
//   scopes() -> [{ workspace, label, plans: [{ plan_id, title, status }] }] — only those the reader may ask in are used.
//   onCreated(row, { dropped }) — the created question's row (the list shape); the host adds it, shows its card open and repaints.
//   onToggle() — the form opened or closed (a host that draws the slot only while it is open repaints there).
//   button is the "+ New question" button and slot the box the form opens in; node holds both for a host that has no place of its own for
//   them (the Questions board's page). The plan page puts the button in the section's header and the slot in the section's body while open.
export function askEntry({ ctx, scopes, fixedPlan = null, onCreated, onToggle = null }) {
  const allowed = () => scopes().filter((s) => canAskIn(ctx, s.workspace));
  if (!allowed().length) return null; // a Viewer sees no entry
  const slotId = `qask-slot-${++seq}`;
  const slot = el('div', { class: 'surf ppr-questions qi-ask-slot', id: slotId });
  slot.hidden = true;
  let form = null;
  const btn = el('button', {
    class: 'ppr-btn qi-ask-open', type: 'button', 'aria-expanded': 'false', 'aria-controls': slotId, 'aria-label': 'New question',
    title: 'Pose a question — with pictures if a picture says it better.',
    onclick: () => (form ? close() : open()),
  }, '+ New question');
  function close() {
    form?.destroy?.();
    form = null;
    replace(slot);
    slot.hidden = true;
    btn.setAttribute('aria-expanded', 'false');
    onToggle?.();
  }
  function open() {
    if (form) { form.focus(); return form; }
    form = askForm({
      scopes: allowed,
      fixedPlan,
      onCancel: close,
      onSent: (row, info) => { close(); onCreated?.(row, info); },
    });
    replace(slot, form.node);
    slot.hidden = false;
    btn.setAttribute('aria-expanded', 'true');
    onToggle?.();
    form.focus();
    return form;
  }
  const node = el('div', { class: 'qi-ask' }, el('div', { class: 'qi-ask-bar' }, btn), slot);
  return { button: btn, slot, node, open, close, isOpen: () => !!form, get form() { return form; } };
}
