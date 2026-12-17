// SPDX-License-Identifier: AGPL-3.0-or-later
// Screen 0 — Connect.
// One field: the token. The URL is implicit — you browsed here.
//
// The page's own root carries the card-system classes, so the sign-in card is a leaf (L2) on
// the page; the bootstrap command's code block is the one inset in the notice (V3 R5: --well, no frame).

import { MOCK, api, setToken, clearToken, ApiError, friendlyMessage } from '../api.js';
import { el, replace, notice, codeBlock } from '../dom.js';
import { CARDS_V2_CLASSES } from '../ui/page.js';

export async function render(container, ctx) {
  const message = el('div', {});

  const tokenInput = el('input', {
    class: 'mono', type: 'password', autocomplete: 'off',
    spellcheck: 'false', placeholder: 'paste your token',
    'aria-label': 'Kaarne token',
  });
  const showCheck = el('input', { type: 'checkbox' });
  showCheck.addEventListener('change', () => {
    tokenInput.type = showCheck.checked ? 'text' : 'password';
  });

  const form = el('form', {},
    el('label', { class: 'field' },
      el('span', {}, 'Token'),
      tokenInput),
    el('label', { class: 'check' }, showCheck, 'Show token'),
    el('button', { class: 'btn btn-primary', type: 'submit' }, 'Connect'));

  form.addEventListener('submit', async (ev) => {
    ev.preventDefault();
    replace(message);
    const token = tokenInput.value.trim();
    if (!token) return;
    setToken(token);
    try {
      ctx.state.me = await api.get('/api/me');
      // The workspace Overview is the default landing page now,
      // not Status.
      ctx.navigate('#/overview');
    } catch (e) {
      clearToken();
      if (e instanceof ApiError && e.code === 'no_principals') {
        // The bootstrap case, shown honestly: the UI hands
        // you the console command instead of offering to create an admin.
        replace(message,
          notice('info',
            el('p', {}, el('strong', {}, 'This server has no members yet.'),
              ' On the machine running the server, create the first administrator from its console:'),
            codeBlock('kaarne --add-principal <your-slug> --admin', 'bootstrap command'),
            el('p', {}, 'This is deliberate: a first-run setup wizard reachable over the network without a credential would reopen every time the database is recreated. Only the console can create the first admin.')));
      } else if (e instanceof ApiError && e.status === 401) {
        replace(message, notice('critical', "That token isn't valid, or it has been revoked."));
      } else {
        replace(message, notice('critical', friendlyMessage(e)));
      }
    }
  });

  replace(container,
    el('div', { class: `connect-wrap ${CARDS_V2_CLASSES} connect-page` },
      el('div', { class: 'card connect-card' },
        el('span', { class: 'wordmark' }, 'kaarne'),
        el('p', { class: 'page-sub' }, 'Sign in with your token to manage workspaces, members and projects.'),
        form,
        message,
        MOCK ? el('p', { class: 'field-help spacer-top' },
          'Mock mode: any token signs in. Use the token "revoked" to see the failure state, or "bootstrap" to see the first-run screen.') : null)));
}
