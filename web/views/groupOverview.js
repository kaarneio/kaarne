// SPDX-License-Identifier: AGPL-3.0-or-later
// The Team group-overview page, reached by clicking the
// sidebar's Team group header ("every group header is itself a
// page"): a stat-tile row plus the group's children restated as cards. It began
// as one shared module for Code / Knowledge / Team; Work, Knowledge and Code have
// their own pages now, so only Team is left.
//
// Team's stats are real: /api/principals already answers them.

import { api } from '../api.js';
import { el, replace, notice, fmtCount } from '../dom.js';
import { pageHeader, CARDS_V2_CLASSES } from '../ui/page.js';
import { card, cardGrid, statTile } from '../ui/card.js';

// state.status is now the shell's own cached /api/status
// fetch (app.js populates it once per session, same as `me`) — reused here
// instead of a second independent fetch for the same endpoint.

const GROUPS = {
  // Only Team lives here. Work, Knowledge and Code are pages of their own now
  // (views/workOverview.js, knowledgeOverview.js, codeOverview.js),
  // routed ahead of / instead of this page in app.js.
  team: {
    title: 'Team',
    sub: 'Members and access.',
    children: () => [
      { label: 'Members', desc: 'Principals, roles and tokens.', href: '#/members' },
    ],
    stats: async () => {
      const principals = await api.get('/api/principals').catch(() => []);
      const active = principals.filter((p) => !p.revokedAt);
      return [
        { label: 'Members', value: fmtCount(active.length) },
        { label: 'Admins', value: fmtCount(active.filter((p) => p.isAdmin).length) },
      ];
    },
  },
};

export async function render(container, ctx) {
  const group = GROUPS[ctx.params[0]];
  if (!group) {
    replace(container, notice('critical', `No such group "${ctx.params[0]}".`));
    return;
  }

  const [stats, children] = await Promise.all([group.stats(ctx.state), group.children(ctx.state)]);

  // The page opts into the card system — one root around its content, so
  // the stat tiles and the child cards are v3 leaf cards (surface, hairline, the corner shadow) like every other page.
  replace(container, el('div', { class: `group-overview ${CARDS_V2_CLASSES}` },
    pageHeader(ctx, { crumbs: [{ label: group.title }], title: group.title, sub: group.sub }),
    el('div', { class: 'grid-tiles' }, stats.map((s) => statTile(s.label, s.value, s.note))),
    // The group-card, migrated onto the kit's own 'tile'
    // variant — card.js's own doc comment
    // already named this exact role ("'tile' compact, grid-friendly
    // (group-card's old role)").
    cardGrid(children.map((c) => card({
      variant: 'tile', title: c.label, href: c.href,
      body: el('div', { class: 'muted' }, c.desc),
    })))));
}
