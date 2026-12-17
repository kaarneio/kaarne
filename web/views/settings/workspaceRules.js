// SPDX-License-Identifier: AGPL-3.0-or-later
// A workspace's "Task rules" card: the
// one workspace flag that had a route and no UI, "refuse self-close of tasks" (v78's
// workspace.refuse_self_close_tasks). On: work(action="update", status="done") from an agent session is refused for a
// task that session spawned or worked in ("report to your lead instead of closing it") — the Verifier / the lead
// closes it. Backed by GET/PUT /api/workspaces/:slug/settings (GET any member, PUT admin; the server re-checks).
//
// One leaf card (form.card.st-card), drawn by settings/workspace.js as its own panel on #/settings/workspace/:slug. A refusal
// is the server's words in the card. No title inside the box -- the panel header is the heading;
// the box starts with its tools row ("who may close a task"), the setting is a key and its control, Save beside it.

import { api, friendlyMessage } from '../../api.js';
import { el, replace, notice } from '../../dom.js';
import { notify } from '../../ui/notices.js'; // UX-NOTICES

export const workspaceSettingsPath = (slug) => `/api/workspaces/${encodeURIComponent(slug)}/settings`;
export const REFUSE_SELF_CLOSE_LABEL = 'Refuse self-close of tasks';

// the tools row a box starts with (the kit's markup, as settings/workspace.js draws it)
const toolsRow = (hint) => el('div', { class: 'ppr-bar cf-tools' }, el('span', { class: 'ppr-tx ppr-hint', 'data-one': '', title: hint }, hint));

/** The card for one workspace; `settings` is a GET answer, or null when the read failed (`error` says why). */
export function taskRulesCard(slug, settings, { error = null } = {}) {
  const message = el('div', { class: 'ws-rules-message' });
  if (!settings) {
    return el('div', { class: 'card st-card ws-rules', dataset: { section: 'rules' } },
      toolsRow('who may close a task'),
      notice('critical', error ?? 'The workspace settings could not be read.'));
  }
  let saved = settings.refuseSelfCloseTasks === true;
  const check = el('input', { type: 'checkbox', name: 'refuseSelfCloseTasks', checked: saved });
  check.checked = saved; // the property, whatever el() did with a false attribute
  const save = el('button', { class: 'btn btn-small btn-primary', type: 'submit', disabled: true }, 'Save');
  check.addEventListener('change', () => { save.disabled = check.checked === saved; });
  const form = el('form', { class: 'card st-card ws-rules', dataset: { section: 'rules' } },
    toolsRow('who may close a task'),
    el('div', { class: 'rows st-rows' },
      el('div', { class: 'row ws-rule', 'data-setting': 'refuseSelfCloseTasks' },
        el('span', { class: 'ws-rule-k' }, 'Self-close'),
        el('span', { class: 'ws-rule-ctl' }, el('label', { class: 'check' }, check, REFUSE_SELF_CLOSE_LABEL), save),
        el('p', { class: 'field-help' },
          'On: an agent session cannot mark done a task it spawned or worked in — it reports to its lead, and the lead or ' +
          'the Verifier closes the task. Off (the default): a session may close its own task.'))),
    message);
  form.addEventListener('submit', async (ev) => {
    ev.preventDefault();
    save.disabled = true;
    replace(message);
    try {
      const next = await api.put(workspaceSettingsPath(slug), { refuseSelfCloseTasks: check.checked });
      saved = next?.refuseSelfCloseTasks === true;
      check.checked = saved;
      notify('Task rules saved.', { variant: 'success', id: 'settings-save' }); // UX-NOTICES
    } catch (e) {
      replace(message, notice('critical', friendlyMessage(e)));
      notify(friendlyMessage(e), { variant: 'error' }); // UX-NOTICES
      save.disabled = check.checked === saved;
    }
  });
  return form;
}

/** Reads the flag and draws the card (a read failure is drawn in the card, never thrown). */
export async function loadTaskRulesCard(slug) {
  try {
    return taskRulesCard(slug, await api.get(workspaceSettingsPath(slug), { fresh: true }));
  } catch (e) {
    return taskRulesCard(slug, null, { error: friendlyMessage(e) });
  }
}
