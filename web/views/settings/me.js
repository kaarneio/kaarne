// SPDX-License-Identifier: AGPL-3.0-or-later
// Split out of the old monolithic settings.js. The
// "Me" tier: the CURRENT principal's own session-launch default
// ("which model I like follows the person, not the workspace")
// plus a real theme setting. This is the ONE tier a non-admin gets (settings/
// index.js gates Instance/Workspace behind ctx.state.me.isAdmin, same as the
// pre-split page did for the whole thing; Me never was admin-gated content —
// it's each principal's own preference).
//
// Theme: app.js's own content-bar "Theme" button (quick cycle: auto → dark →
// light) stays exactly as it is — this page adds a real, explicit 3-way
// picker for the same localStorage key ('kaarne.theme'), same "preference,
// not a secret" reasoning app.js's own THEME_KEY comment already gives.
// Deliberately reads/writes that key directly rather than importing from
// app.js (views don't import back from the shell module) — same convention
// the workspace/project switcher's own localStorage use already follows.

import { api, friendlyMessage } from '../../api.js';
import { el, replace, notice } from '../../dom.js';
import { providerPicker } from '../providerPicker.js';
import { notify } from '../../ui/notices.js'; // UX-NOTICES
import { staleThresholdField } from '../../ui/staleCard.js';
import { openInTabPref } from '../../ui/notifyTab.js';
import { subPanel, sectionCard } from './subPanel.js';
import { readKey, removeKey, writeKey } from '../../ui/prefs.js';

const THEME_KEY = 'kaarne.theme';

function themePicker() {
  const current = readKey(THEME_KEY) || 'auto';
  const select = el('select', {},
    el('option', { value: 'auto' }, 'Auto (follow system)'),
    el('option', { value: 'dark' }, 'Dark'),
    el('option', { value: 'light' }, 'Light'));
  select.value = current;
  select.addEventListener('change', () => {
    if (select.value === 'auto') delete document.documentElement.dataset.theme, removeKey(THEME_KEY);
    else { document.documentElement.dataset.theme = select.value; writeKey(THEME_KEY, select.value); }
  });
  return select;
}

// "Open notifications in a new tab" — default ON, kept in this browser like the theme.
export function openInTabField(prefs = openInTabPref) {
  const box = el('input', { type: 'checkbox', id: 'me-notify-tab', 'aria-label': 'Open notifications in a new tab' });
  box.checked = prefs.get();
  box.addEventListener('change', () => { prefs.set(box.checked); });
  return el('label', { class: 'check' }, box, ' Open notifications in a new tab');
}

export async function renderMeSettings(container, ctx, endpoints) {
  // GET /api/me/session-default (ApiRoutes.cpp, added alongside this task's
  // continuation) reads the PERSONAL row only — genuinely workspace-
  // independent, unlike GET /api/workspaces/:slug/me/session-default
  // (which additionally resolves a workspace fallback the Me tier has no
  // business showing: what a principal gets in some OTHER workspace they
  // haven't visited is not "my defaults"). Acceptance criterion this
  // satisfies: "every settings endpoint reachable without a workspace
  // selected except workspace/:slug."
  let myDefault;
  try {
    myDefault = await api.get('/api/me/session-default');
  } catch (e) {
    replace(container, notice('critical', friendlyMessage(e)));
    return;
  }

  let pendingMyDefault = {
    endpointId: myDefault.endpointId || '',
    model: myDefault.model || '',
    effort: myDefault.effort || '',
    permissionMode: myDefault.permissionMode || '',
  };
  const myDefaultPicker = providerPicker(endpoints, myDefault, (next) => {
    pendingMyDefault = next;
    replace(myDefaultMessage);
  });
  const myDefaultSaveBtn = el('button', { class: 'btn btn-small btn-primary', type: 'button' }, 'Save my defaults');
  const myDefaultMessage = el('div', {});
  myDefaultSaveBtn.addEventListener('click', async () => {
    myDefaultSaveBtn.disabled = true;
    replace(myDefaultMessage);
    try {
      const body = { ...pendingMyDefault };
      if (body.useTeamKey && body.endpointId) {
        const resolved = await api.post(`/api/endpoints/${encodeURIComponent(body.endpointId)}/resolve-credential`, {});
        if (resolved.credentialId) body.credentialId = resolved.credentialId;
      }
      delete body.useTeamKey;
      await api.put('/api/me/session-default', body);
      replace(myDefaultMessage, notice('good', 'Saved.'));
      notify('Your session defaults are saved.', { variant: 'success', id: 'settings-save' }); // UX-NOTICES
    } catch (e) {
      replace(myDefaultMessage, notice('critical', friendlyMessage(e)));
      notify(friendlyMessage(e), { variant: 'error' }); // UX-NOTICES
    } finally {
      myDefaultSaveBtn.disabled = false;
    }
  });

  // "Appearance & my defaults": ONE leaf card, a row per setting —
  // my session default (the provider picker + its Save), theme, going stale. Same controls, same saves.
  const row = (title, help, ...controls) => el('div', { class: 'row st-row' },
    el('span', { class: 'lbl' }, title),
    el('span', { class: 'ctl' }, ...controls, help ? el('p', { class: 'field-help' }, help) : null));
  replace(container,
    subPanel({
      key: 'me-defaults', title: 'My defaults', summary: 'yours alone — my session default wins over the workspace\'s, for me only',
      body: sectionCard('st-me', el('div', { class: 'rows st-rows' },
        row('My session default',
          'Your OWN session-launch preference — wins over each workspace\'s own session default, for you only. ' +
          'Presets (per-endpoint, under Settings → Endpoints) are a further one-click shortcut on top of this.',
          myDefaultPicker, myDefaultSaveBtn, myDefaultMessage),
        row('Theme', 'The content bar\'s "Theme" button still cycles auto → dark → light for a quick change; this sets the same preference explicitly.',
          themePicker()),
        row('Notifications', 'A click on a notification (the bell, the Overview, the board’s Needs you) opens its target in a new dashboard tab, so the page you were on stays open. Off: it replaces the current page. Ctrl/Cmd-click or middle-click always opens a tab. Yours alone, kept in this browser.',
          openInTabField()),
        row('Going stale', 'How many days without an update before an open task, plan or question shows up under "Going stale" on the dashboard. Yours alone, kept in this browser.',
          staleThresholdField()))),
    }).element);
}
