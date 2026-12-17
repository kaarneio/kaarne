// SPDX-License-Identifier: AGPL-3.0-or-later
// The two create forms — "+ New workspace" and "+ New project" — shared by the places that
// create: the Configure hub (views/configure.js; the classic switcher panel that
// shared them is retired). Moved out of app.js unchanged in behaviour:
// each is ui/form.js's createCard(), the same slug rule, the same two API calls, the same
// field errors.
//
// What happens AFTER a create is the caller's: the form calls `onCreated(row)` once the API has
// answered, and the caller closes its surface / switches context / navigates.
// The card appears in the surface it creates into, so `onCancel` is the caller's own
// collapse too. This module imports nothing from a view and never navigates by itself.

import { api } from '../api.js';
import { el } from '../dom.js';
import { notify } from '../ui/notices.js'; // UX-NOTICES
import { field, createCard, SLUG_RE, fieldError, routeFieldError } from '../ui/form.js';

// newWorkspaceCard(onCancel, onCreated) -> card node. onCreated(ws) gets the created row
// ({ slug, label, ... }) from POST /api/workspaces.
export function newWorkspaceCard(onCancel, onCreated) {
  const slugInput = el('input', { type: 'text', class: 'mono', placeholder: 'game-projects', spellcheck: 'false' });
  const labelInput = el('input', { type: 'text', placeholder: 'Game Projects' });
  const slugFieldNode = field('Slug', slugInput);
  const labelFieldNode = field('Label', labelInput);
  return createCard({
    title: '+ New workspace',
    fields: [slugFieldNode, labelFieldNode],
    onCancel,
    onSubmit: async () => {
      fieldError(slugFieldNode, null);
      const slug = slugInput.value.trim();
      if (!SLUG_RE.test(slug)) {
        const err = 'Slug must be lowercase letters, digits and hyphens.';
        fieldError(slugFieldNode, err);
        throw new Error(err);
      }
      try {
        const ws = await api.post('/api/workspaces', { slug, label: labelInput.value.trim() });
        notify(`Workspace ${slug} created.`, { variant: 'success', id: 'create-workspace' }); // UX-NOTICES
        onCreated(ws);
      } catch (e) {
        routeFieldError(e, { bad_slug: slugFieldNode, exists: slugFieldNode });
        throw e;
      }
    },
  });
}

// newProjectCard(wsSlug, onCancel, onCreated) -> card node. onCreated({ wsSlug, repoKey }) runs
// after POST /api/workspaces/:slug/repos.
export function newProjectCard(wsSlug, onCancel, onCreated) {
  const keyInput = el('input', { type: 'text', class: 'mono', placeholder: 'crawler', spellcheck: 'false' });
  const labelInput = el('input', { type: 'text', placeholder: 'Crawler' });
  const keyFieldNode = field('Repo key', keyInput);
  const labelFieldNode = field('Label', labelInput);
  return createCard({
    title: `+ New project in ${wsSlug}`,
    submitLabel: 'Register',
    fields: [keyFieldNode, labelFieldNode],
    onCancel,
    onSubmit: async () => {
      fieldError(keyFieldNode, null);
      const repoKey = keyInput.value.trim();
      if (!SLUG_RE.test(repoKey)) {
        const err = 'Repo key must be lowercase letters, digits and hyphens.';
        fieldError(keyFieldNode, err);
        throw new Error(err);
      }
      try {
        await api.post(`/api/workspaces/${wsSlug}/repos`, { repoKey, label: labelInput.value.trim() });
        notify(`Project ${repoKey} registered.`, { variant: 'success', id: 'create-project' }); // UX-NOTICES
        onCreated({ wsSlug, repoKey });
      } catch (e) {
        routeFieldError(e, { bad_slug: keyFieldNode, exists: keyFieldNode });
        throw e;
      }
    },
  });
}
