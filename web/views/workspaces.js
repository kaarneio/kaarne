// SPDX-License-Identifier: AGPL-3.0-or-later
// Screen 1 — Workspaces.
//
// The create form sits behind a "+ New workspace" pageHeader action that reveals
// ui/form.js's createCard() at the top of the list, and the delete
// confirmation goes through ui/dialog.js's confirm({typeToConfirm}) — the
// type-the-slug-to-confirm gate, not hand-rolled here. Every mutation
// below patches the already-fetched `workspaces` array (via keyedList) from
// the echoed row instead of ctx.refresh()'s full GET /api/workspaces
// re-fetch — this file no longer calls ctx.refresh() at all.
//
// Styled by V2-BASE §3 and R1–R6: panelPage({ v2: true }) with one L1 panel (always drawn, so no strip) that
// holds the "+ New workspace" create card (a leaf with its accent bar) and ONE leaf card whose table cells are the rows
// (hairline rules, no frames); the Delete button keeps its own frame.

import { api, friendlyMessage } from '../api.js';
import { el, replace, notice } from '../dom.js';
import { panelPage } from '../ui/page.js';
import { field, createCard, fieldError, routeFieldError } from '../ui/form.js';
import { confirm } from '../ui/dialog.js';
import { keyedList } from '../ui/list.js';
import { mountPage } from './workPagePanels.js';

export async function render(container, ctx) {
  const workspaces = await api.get('/api/workspaces');
  const isAdmin = !!ctx.state.me?.isAdmin;
  const message = el('div', {});
  const createSlot = el('div', {});

  function workspaceRow(w) {
    const tr = el('tr', { class: 'row-link', tabindex: '0' },
      el('td', {}, el('span', { class: 'mono' }, w.slug)),
      el('td', {}, w.label),
      el('td', { class: 'num' }, w.projectCount ?? 0),
      el('td', { class: 'num' }, w.memberCount ?? 0),
      el('td', {},
        isAdmin ? el('button', {
          class: 'btn btn-small btn-danger', type: 'button',
          title: 'Delete this workspace (asks for typed confirmation first).',
          onclick: (ev) => { ev.stopPropagation(); deleteWorkspace(w); },
        }, 'Delete') : null));
    const open = () => ctx.navigate(`#/workspaces/${w.slug}`);
    tr.addEventListener('click', open);
    tr.addEventListener('keydown', (ev) => { if (ev.key === 'Enter') open(); });
    return tr;
  }

  const tbody = el('tbody', {});
  const list = keyedList(tbody, {
    key: (w) => w.slug,
    renderItem: workspaceRow,
    emptyText: isAdmin
      ? 'No workspaces yet — use "+ New workspace" above to create one.'
      : 'No workspaces yet. Ask an administrator to add you to one — you only see workspaces you belong to.',
  });
  list.set(workspaces);

  // The delete cascade is designed now (Storage::delete_workspace): repos
  // are detached to Unassigned, memberships removed, memories unbound to
  // global — nothing indexed and no memory is destroyed. The gate here is
  // the GitHub pattern: danger styling + type-the-slug-to-confirm, because
  // "severs every binding of a whole workspace" is one click too cheap
  // without it.
  async function deleteWorkspace(w) {
    const ok = await confirm({
      title: `Delete workspace "${w.label}"?`,
      body: `This detaches its ${w.projectCount} project(s) to Unassigned, removes its ${w.memberCount} membership(s), ` +
        'and unbinds its memories (they become global). Indexed content and memories are NOT deleted — ' +
        'but the workspace, its slug, and every binding to it are gone. Agents and .mcp.json files naming ' +
        `"${w.slug}/..." repos will fail until the projects are adopted into a workspace again.`,
      confirmLabel: 'Delete this workspace',
      danger: true,
      typeToConfirm: w.slug,
    });
    if (!ok) return;
    try {
      const summary = await api.del(`/api/workspaces/${encodeURIComponent(w.slug)}`);
      list.remove(w.slug);
      replace(message, notice('good',
        `Workspace "${w.slug}" deleted. ${summary.detachedRepos} project(s) moved to Unassigned, ` +
        `${summary.removedMembers} membership(s) removed, ${summary.unboundMemories} memorie(s) became global.`));
    } catch (e) {
      replace(message, notice('critical', friendlyMessage(e)));
    }
  }

  // ---- "+ New workspace" (slides into the top of the list it creates
  // into) --------------------------------------------------------------------

  let createOpen = false;
  function closeCreate() { createOpen = false; drawCreate(); }
  function drawCreate() {
    if (!createOpen) { replace(createSlot); return; }

    const slugInput = el('input', { type: 'text', class: 'mono', placeholder: 'game-projects', spellcheck: 'false' });
    const labelInput = el('input', { type: 'text', placeholder: 'Game Projects' });
    const slugFieldNode = field('Slug', slugInput, {
      help: 'Permanent — agents and kaarne-index name workspaces by slug in tool arguments, committed .mcp.json files and shell history.',
    });
    const labelFieldNode = field('Label', labelInput);

    const cc = createCard({
      title: '+ New workspace',
      fields: [slugFieldNode, labelFieldNode],
      onCancel: closeCreate,
      onSubmit: async () => {
        fieldError(slugFieldNode, null);
        const slug = slugInput.value.trim();
        if (!/^[a-z0-9][a-z0-9-]*$/.test(slug)) {
          const err = 'Slug must be lowercase letters, digits and hyphens, starting with a letter or digit.';
          fieldError(slugFieldNode, err);
          throw new Error(err);
        }
        try {
          const ws = await api.post('/api/workspaces', { slug, label: labelInput.value.trim() });
          list.upsert(ws, true);
          closeCreate();
        } catch (e) {
          routeFieldError(e, { bad_slug: slugFieldNode, exists: slugFieldNode });
          throw e;
        }
      },
    });
    replace(createSlot, cc);
  }

  const page = panelPage({
    ctx,
    key: 'workspaces',
    header: {
      crumbs: [{ label: 'Workspaces' }],
      title: 'Workspaces',
      sub: 'A workspace groups projects and members. Open one to register projects and see what has been indexed.',
      actions: isAdmin
        ? [el('button', {
            class: 'btn btn-primary btn-small', type: 'button',
            onclick: () => { createOpen = true; drawCreate(); },
          }, '+ New workspace')]
        : [],
    },
    panels: [{
      id: 'workspaces', title: 'Workspaces', icon: 'folder', noHide: true,
      mount(body) {
        replace(body, message, createSlot,
          el('div', { class: 'surf workspaces-card' },
            el('table', {},
              el('thead', {}, el('tr', {},
                el('th', {}, 'Slug'), el('th', {}, 'Label'),
                el('th', { class: 'num' }, 'Projects'), el('th', { class: 'num' }, 'Members'),
                el('th', {}, ''))),
              tbody)));
      },
    }],
    v2: true,
  });
  page.element.classList.add('workspaces-page');
  page.setSummary('workspaces', isAdmin ? 'showing all workspaces' : 'showing your workspaces');
  return mountPage(container, page);
}
