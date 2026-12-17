// SPDX-License-Identifier: AGPL-3.0-or-later
// Screen 2 — Members and tokens, #/members and #/settings/members (one view).
// The one place the UI has exactly one chance to get something right: the one-time token panel.
//
// Built on the kit (ui/rowCard.js, ui/glance.js):
//   - a strip: Members, Admins, Workspaces, Revoked;
//   - the groups Administrators, Members, Revoked (folded); a member is ONE LINE that opens in place into a child card: the band
//     carries the slug, Regenerate token and Revoke; the tabs are Access (a table: Workspace, Member, May write, What that means),
//     Role (the admin switch and the last-admin rule) and Token (what the page knows of it);
//   - "+ New member" is a child card with a band; its form has a tick per workspace. POST /api/principals takes ONE workspace: the
//     first ticked one goes in it, every further tick is one PUT /api/workspaces/:ws/members/:slug (after the token is on the page);
//   - the one-time token is its own section card, "Token for <slug>", above Members (columns.top), the warning edge on its box. Its
//     text, its two snippets and the "I have copied" check before Close are the panel's specified text, word for word;
//   - NEW section "The role ladder" (columns.detail: a second stack from a 1900 px window, style.css);
//   - a non-admin gets the denied state block.
// NOT SERVED BY THE DAEMON: the "last used" time of a token (not drawn, not stubbed).
// The "Member" tick works both ways. Ticking it is PUT canWrite false; unticking it is
// DELETE /api/workspaces/:ws/members/:slug. A 200 echoes the principal row (the workspace gone from memberships) and the tick
// stays cleared; a refusal (404 not a member, 409 last_membership, 403, ...) puts the tick back and shows the daemon's own message
// VERBATIM. A daemon without the route (a 405, or a 404 with no daemon error body) gets the honest line NO_ROUTE and the tick as it
// was. The requests are the old page's: GET principals, workspaces, status; POST principals, the token and revoke routes, PATCH
// principal, PUT member, DELETE member.
//
// Every mutation below patches the already-fetched `principals` array from the echoed row and redraws the groups locally (no
// re-fetch): an admin switch and a revoke change OTHER rows' "last admin" state too, which is why the whole list is drawn again, and
// a membership tick changes the line of its row. Open rows, the tab of each and the folded group survive a redraw.
// V3 R5: a bar is a card's own left edge, never inside an inset — the token box is a leaf with its own 3px warning edge; its token
// field is the card's input, its two code blocks are the card's insets (--well, no frame).

import { api, friendlyMessage } from '../api.js';
import { el, replace, notice, fmtDate, copyButton, codeBlock } from '../dom.js';
import { panelPage, pageHeader, CARDS_V2_CLASSES, PAGE_WIDE_FROM_PX, PAGE_STACKS_MIN_PX } from '../ui/page.js';
import { field, createCard, SLUG_RE, fieldError, routeFieldError } from '../ui/form.js';
import { confirm, toast } from '../ui/dialog.js';
import { rowGroup, rowCard } from '../ui/rowCard.js';
import { glance } from '../ui/glance.js';
import { scopeWorkspace, storedScope } from '../ui/scope.js';
import { mountPage } from './workPagePanels.js';

// A code block that is an inset (V3 R5: --well, no frame) — the page's one place a block sits inside a card.
const insetBlock = (node) => { node.classList.add('inset'); return node; };

const PAGE_KEY = 'members';
const plural = (n, one, many) => `${n} ${n === 1 ? one : many}`;
const keyOf = (slug) => el('span', { class: 'cf-key' }, slug);
const hintOf = (text) => el('span', { class: 'ppr-tx ppr-hint', 'data-one': '', title: text }, text);
const toolsRow = (hint, ...right) => el('div', { class: 'ppr-bar cf-tools' }, hintOf(hint), right.length ? [el('span', { class: 'ppr-sp' }), right] : null);
const chipOf = (label, tone = '') => el('span', { class: `ppr-chip${tone ? ` ${tone}` : ''}` }, label);
const dotChip = (label, tone) => el('span', { class: `ppr-chip ${tone}` }, el('span', { class: `ppr-dot ${tone}`, 'aria-hidden': 'true' }), label);
const facts = (pairs) => el('div', { class: 'ppr-facts' }, pairs.map(([k, v]) => el('div', { class: 'ppr-fact', 'data-fact': k }, el('span', { class: 'ppr-k' }, k), el('div', { class: 'ppr-v' }, v))));

const NO_ROUTE = 'This server cannot remove a membership yet.';
// A daemon that predates DELETE /api/workspaces/:ws/members/:slug answers 405, or 404 with no { error: { code } } body (the router's own
// miss); every 404 the route itself sends carries code "not_found" and a reason, and is shown as the daemon wrote it.
const routeMissing = (e) => e?.status === 405 || (e?.status === 404 && (e.code === undefined || e.code === 'error'));
const READ_WRITE = 'reads, and may change work, memories and settings there';
const LAST_ADMIN = 'This is the only administrator. Removing the last admin would lock everyone out of this screen; make someone else an admin first.';
const ADMIN_TIP = 'Administrators can create workspaces, mint and revoke tokens, and register projects.';

// A child card with no row of its own (the create form): the kit's child-card markup, as configure.js draws its create forms.
function childCard({ kind, title, rest = null, actions = [], body }) {
  const bodyId = `mb-child-${kind}`;
  const label = [title, rest].filter(Boolean).join(' ');
  const cbody = el('div', { class: 'ppr-cbody', id: bodyId }, body);
  const node = el('div', { class: 'ppr-open ppr-child mb-create', 'data-state': 'expanded', 'data-create': kind });
  const chev = el('button', {
    class: 'ppr-chev', type: 'button', 'aria-expanded': 'true', 'aria-controls': bodyId, 'aria-label': `Collapse ${label}`, title: 'Collapse or expand this card',
    onclick: () => {
      const open = chev.getAttribute('aria-expanded') !== 'true';
      chev.setAttribute('aria-expanded', open ? 'true' : 'false');
      chev.setAttribute('aria-label', `${open ? 'Collapse' : 'Expand'} ${label}`);
      cbody.hidden = !open;
      if (open) cbody.removeAttribute('hidden'); else cbody.setAttribute('hidden', '');
      node.setAttribute('data-state', open ? 'expanded' : 'collapsed');
    },
  }, el('span', { 'aria-hidden': 'true' }, '▸'));
  node.append(
    el('div', { class: 'ppr-chead' }, chev,
      el('div', { class: 'ppr-ctitle' }, el('span', { class: 'ppr-tx', 'data-one': '', title: label }, el('b', {}, title), rest ? [' ', el('span', { class: 'rest' }, rest)] : null)),
      actions.length ? el('div', { class: 'ppr-cact' }, actions) : null),
    cbody);
  return node;
}

// The page a non-admin gets: the header and one state block.
function deniedPage(container, ctx) {
  const me = ctx.state?.me ?? {};
  const home = me.workspaces?.[0]?.slug ?? null;
  replace(container, el('div', { class: `${CARDS_V2_CLASSES} members-page` },
    pageHeader(ctx, { crumbs: [{ label: 'Members' }], title: 'Members', sub: 'Who may sign in, with which token, and where each may write. Administrators only.' }),
    el('div', { class: 'surf mb-state is-warn', role: 'status' },
      el('div', { class: 'mb-glyph', 'aria-hidden': 'true' }, '!'),
      el('div', { class: 'mb-state-text' },
        el('h3', {}, 'Members are managed by administrators'),
        el('p', {}, 'You are signed in as a member. You can see who belongs to a workspace on that workspace\'s page.'),
        el('div', { class: 'mb-acts' },
          home ? el('a', { class: 'btn btn-small btn-primary', href: `#/workspaces/${home}`, 'data-act': 'open-workspace' }, `Open ${home}`) : null,
          el('a', { class: 'btn btn-small', href: '#/configure', 'data-act': 'configure' }, 'Configure'))))));
}

export async function render(container, ctx) {
  if (!ctx.state?.me?.isAdmin) {
    deniedPage(container, ctx);
    return;
  }

  const [principals, workspaces, status] = await Promise.all([
    api.get('/api/principals'),
    api.get('/api/workspaces'),
    api.get('/api/status').catch(() => null),
  ]);
  const serverUrl = status?.bind ?? window.location.origin;
  const me = ctx.state.me;
  const message = el('div', { class: 'mb-message' });
  const tokenSlot = el('div', {});
  const stripSlot = el('div', { class: 'mb-strip' });
  const groupsSlot = el('div', { class: 'cf-groups mb-groups' });
  const createSlot = el('div', { class: 'mb-create-slot' });
  let page = null; // set once panelPage is built; redraw() runs before and after it

  const isActive = (p) => !p.revokedAt;
  const activeAdmins = () => principals.filter((p) => p.isAdmin && !p.revokedAt);
  const isLastAdmin = (p) => p.isAdmin && !p.revokedAt && activeAdmins().length <= 1;
  const membershipOf = (p, slug) => (p.memberships ?? []).find((x) => x.workspace === slug) ?? null;

  // What survives a redraw: the open rows, the tab each shows, the folded Revoked group, the control that had the focus.
  const openRows = new Set();
  const tabOf = new Map();
  let revokedOpen = false;
  let refocus = null; // { slug, sel } — a [data-*] attribute selector inside that member's card

  // ---- the one-time token section (columns.top) ----------------------------------------------------------------------------

  function tokenSection() { return page?.element.querySelector('[data-panel-id="token"]') ?? null; }

  function closeTokenPanel() {
    replace(tokenSlot);
    const section = tokenSection();
    if (section) section.hidden = true;
    page?.setSummary('token', '');
  }

  function showTokenPanel(principalSlug, token) {
    const copied = el('input', { type: 'checkbox' });
    const closeBtn = el('button', { class: 'btn btn-primary', type: 'button', disabled: true }, 'Close');
    copied.addEventListener('change', () => {
      closeBtn.disabled = !copied.checked;
      page?.setSummary('token', copied.checked ? 'copied' : 'not copied yet');
    });
    // Just dismiss — the principal row this token belongs to is already patched into `principals`/the list (both the create and
    // regenerate call sites do that before ever opening this panel), so there is nothing left to fetch by closing it.
    closeBtn.addEventListener('click', closeTokenPanel);

    const tokenField = el('input', {
      class: 'token-field', type: 'text', readonly: 'readonly',
      value: token, spellcheck: 'false', 'aria-label': 'token',
    });
    tokenField.addEventListener('focus', () => tokenField.select());

    const mcpJson = [
      '{',
      '  "mcpServers": {',
      '    "kaarne": {',
      '      "type": "http",',
      `      "url": "${serverUrl}/mcp",`,
      '      "headers": { "Authorization": "Bearer ${KAARNE_TOKEN}" }',
      '    }',
      '  }',
      '}',
    ].join('\n');

    replace(tokenSlot,
      el('div', { class: 'token-panel surf is-warn', role: 'alertdialog', 'aria-label': 'one-time token' },
        // Warning above the token, not below — people stop reading once they see the thing they came for.
        el('p', { class: 'warning-first' },
          `This token for ${principalSlug} is shown once. When you leave this page it is gone — kaarne stores only its SHA-256 hash and cannot show it again. Navigating away or refreshing loses it permanently.`),
        el('div', { class: 'meter-row' }, tokenField, copyButton(token)),
        el('div', { class: 'token-artifacts' },
          el('h3', {}, 'Environment variable for their shell'),
          insetBlock(codeBlock(`KAARNE_TOKEN=${token}`, 'environment variable')),
          el('h3', {}, '.mcp.json for their checkout (reads KAARNE_TOKEN from the environment)'),
          insetBlock(codeBlock(mcpJson, 'mcp.json block'))),
        el('div', { class: 'token-panel-close' },
          el('label', { class: 'check' }, copied, 'I have copied this token'),
          closeBtn)));
    const section = tokenSection();
    if (section) {
      const title = section.querySelector('.panel-title');
      if (title) title.textContent = `Token for ${principalSlug}`;
      section.hidden = false;
      page.layout.set('token', 'expanded'); // a card the reader folded earlier must not hide the one chance to copy
      section.scrollIntoView?.({ behavior: 'smooth', block: 'nearest' });
    }
    page?.setSummary('token', 'not copied yet');
  }

  // ---- the lines -------------------------------------------------------------------------------------------------------------

  // A tick on the Access table: "Member" (ticked: PUT canWrite false; cleared: DELETE the membership) or "May write" (PUT canWrite = the tick).
  function tick(p, ws, kind) {
    const m = membershipOf(p, ws.slug);
    const input = el('input', {
      type: 'checkbox', checked: kind === 'write' ? !!m?.canWrite : !!m,
      disabled: !!p.revokedAt, 'data-tick': `${ws.slug}:${kind}`,
      'aria-label': `${kind === 'write' ? 'May write' : 'Member'}: ${p.slug} in ${ws.slug}`,
    });
    input.addEventListener('change', async () => {
      // One request per tick: a tick on a non-member adds them (PUT, canWrite as ticked); clearing "Member" removes the membership.
      const removing = kind === 'member' && !input.checked;
      try {
        const path = `/api/workspaces/${ws.slug}/members/${p.slug}`;
        const updated = removing ? await api.del(path) : await api.put(path, { canWrite: kind === 'write' ? input.checked : false });
        Object.assign(p, updated);
        replace(message);
        refocus = { slug: p.slug, sel: `[data-tick="${ws.slug}:${kind}"]` };
        redraw();
      } catch (e) {
        input.checked = !input.checked;
        replace(message, notice('critical', removing && routeMissing(e) ? NO_ROUTE : friendlyMessage(e)));
      }
    });
    const text = kind === 'write' ? 'can write' : 'member';
    const title = kind === 'write'
      ? (m ? `can_write in ${ws.slug}` : `not yet a member of ${ws.slug}; ticking adds them with can_write`)
      : (m ? `a member of ${ws.slug}: clearing the tick removes the membership (the server refuses the last one)` : `not a member of ${ws.slug}: ticking adds them, without can_write`);
    return el('label', { class: 'check', title }, input, text);
  }

  function accessRow(p, ws) {
    const m = membershipOf(p, ws.slug);
    if (p.isAdmin) {
      return el('tr', { 'data-ws': ws.slug },
        el('td', {}, keyOf(ws.slug)), el('td', {}, 'admin'),
        el('td', {}, el('span', { class: 'cf-yes', 'aria-hidden': 'true' }, '✓'), ' always'),
        el('td', { class: 'sub' }, 'an admin reads and writes every workspace'));
    }
    const meaning = m ? (m.canWrite ? READ_WRITE : 'reads only') : 'does not see this workspace';
    return el('tr', { 'data-ws': ws.slug },
      el('td', {}, keyOf(ws.slug)),
      el('td', {}, tick(p, ws, 'member')),
      el('td', {}, tick(p, ws, 'write')),
      el('td', { class: 'sub' }, meaning));
  }

  function accessPane(p) {
    if (!workspaces.length) return el('p', { class: 'muted small' }, 'There is no workspace yet.');
    return [
      el('div', { class: 'ppr-tblwrap' }, el('table', { class: 'mb-access' },
        el('thead', {}, el('tr', {}, el('th', {}, 'Workspace'), el('th', {}, 'Member'), el('th', {}, 'May write'), el('th', {}, 'What that means'))),
        el('tbody', {}, workspaces.map((ws) => accessRow(p, ws))))),
      el('p', { class: 'muted small mb-read' }, 'Each tick is one request (PUT or DELETE /api/workspaces/:ws/members/:slug); nothing else on the page changes.'),
    ];
  }

  function rolePane(p) {
    const last = isLastAdmin(p);
    const btn = el('button', {
      class: 'btn btn-small', type: 'button', 'data-act': 'admin', disabled: !!p.revokedAt || last,
      title: last ? LAST_ADMIN : (p.revokedAt ? null : ADMIN_TIP),
    }, p.isAdmin ? 'Demote' : 'Make admin');
    btn.addEventListener('click', async () => {
      try {
        const updated = await api.patch(`/api/principals/${p.slug}`, { isAdmin: !p.isAdmin });
        Object.assign(p, updated);
        // Every OTHER row's "last admin" state can change too (one admin switch can make someone else become/stop being the last
        // one) — a full redraw from the now-patched `principals` array, still zero extra requests.
        refocus = { slug: p.slug, sel: '[data-act="admin"]' };
        redraw();
      } catch (e) {
        replace(message, notice('critical', friendlyMessage(e)));
      }
    });
    const badge = last ? chipOf('last admin', 'warn') : p.isAdmin ? chipOf('admin', 'accent') : chipOf('member', 'good');
    const text = last
      ? 'The only active admin: cannot be demoted or revoked until another admin exists.'
      : p.isAdmin
        ? 'An admin manages members, workspaces and the instance settings.'
        : 'Not an admin. An admin manages members, workspaces and the instance settings.';
    return el('div', { class: 'mb-gate', 'data-gate': last ? 'last-admin' : p.isAdmin ? 'admin' : 'member' },
      badge, el('b', { class: 'mb-gate-t' }, 'Administrator'), el('span', { class: 'mb-gate-d' }, text), btn);
  }

  function tokenPane(p) {
    const pairs = [
      ['Token', p.revokedAt ? 'revoked' : 'active'],
      ['Created', el('span', { title: p.createdAt ?? '' }, fmtDate(p.createdAt))],
    ];
    if (p.revokedAt) pairs.push(['Revoked', el('span', { title: p.revokedAt }, fmtDate(p.revokedAt))]);
    return [
      facts(pairs),
      el('p', { class: 'muted small mb-read' }, 'The token itself is shown once, when it is made, and never again: the page holds no copy. Regenerate makes a new one and shows it once.'),
    ];
  }

  function regenerateButton(p) {
    const regen = el('button', { class: 'btn btn-small', type: 'button', 'data-act': 'regenerate', title: 'A confirm dialog first; the old token stops working at once' }, 'Regenerate token');
    regen.addEventListener('click', async () => {
      // Reissue, not reveal: keeps principal_id stable so memory.author_id history survives — the only recovery that does.
      const ok = await confirm({
        title: `Regenerate the token for ${p.slug}?`,
        body: 'Their current token stops working immediately.',
        confirmLabel: 'Regenerate',
      });
      if (!ok) return;
      try {
        const res = await api.post(`/api/principals/${p.slug}/token`);
        showTokenPanel(p.slug, res.token);
        toast(`New token issued for ${p.slug}.`, { kind: 'good' });
      } catch (e) {
        replace(message, notice('critical', friendlyMessage(e)));
        toast(`Could not regenerate the token for ${p.slug}.`, { kind: 'critical' });
      }
    });
    return regen;
  }

  function revokeButton(p) {
    const revoke = el('button', { class: 'btn btn-small btn-danger', type: 'button', 'data-act': 'revoke', title: 'A confirm dialog first' }, 'Revoke');
    revoke.addEventListener('click', async () => {
      const ok = await confirm({
        title: `Revoke ${p.slug}?`,
        body: 'Their token stops working immediately. The member row stays — their authored memories keep their name.',
        confirmLabel: 'Revoke', danger: true,
      });
      if (!ok) return;
      try {
        const updated = await api.post(`/api/principals/${p.slug}/revoke`);
        Object.assign(p, updated);
        openRows.delete(p.slug); // the member moves to the folded Revoked group
        redraw();
        toast(`${p.slug} revoked.`, { kind: 'good' });
      } catch (e) {
        replace(message, notice('critical', friendlyMessage(e)));
        toast(`Could not revoke ${p.slug}.`, { kind: 'critical' });
      }
    });
    return revoke;
  }

  function actionsOf(p) {
    if (p.revokedAt) return [el('span', { class: 'muted small' }, `revoked ${fmtDate(p.revokedAt)}`)];
    if (p.slug === me.slug) {
      return [regenerateButton(p), el('span', { class: 'muted small', title: 'You cannot revoke your own token from the UI. Use the server console.' }, '(you)')];
    }
    return [regenerateButton(p), revokeButton(p)];
  }

  // "writes in kaarne, vault" / "reads kaarne · writes nowhere" — what the member may reach, in one line.
  function reachLine(p) {
    if (p.isAdmin) return 'writes everywhere: an admin';
    const ms = p.memberships ?? [];
    const writes = ms.filter((m) => m.canWrite).map((m) => m.workspace);
    const reads = ms.filter((m) => !m.canWrite).map((m) => m.workspace);
    if (!ms.length) return 'in no workspace yet';
    if (!writes.length) return `reads ${reads.join(', ')} · writes nowhere`;
    return `writes in ${writes.join(', ')}${reads.length ? ` · reads ${reads.join(', ')}` : ''}`;
  }

  function memberItem(p) {
    const you = p.slug === me.slug;
    const rest = [p.label && p.label !== p.slug ? p.label : null, you ? '(you)' : null].filter(Boolean).join(' ') || null;
    const item = rowCard({
      id: p.slug, ord: p.slug.slice(0, 1), title: keyOf(p.slug), rest, line: reachLine(p),
      chip: p.revokedAt ? dotChip('revoked', 'crit') : dotChip('token active', 'good'),
      when: fmtDate(p.revokedAt ?? p.createdAt), state: p.isAdmin && !p.revokedAt ? 'live' : null,
      open: openRows.has(p.slug),
      onToggle: (open) => { if (open) openRows.add(p.slug); else openRows.delete(p.slug); },
      card: {
        title: keyOf(p.slug), rest,
        chips: [chipOf(p.isAdmin ? 'admin' : 'member', p.isAdmin ? 'accent' : ''), p.revokedAt ? dotChip('revoked', 'crit') : null].filter(Boolean),
        actions: actionsOf(p),
        tab: tabOf.get(p.slug),
        onTab: (key) => tabOf.set(p.slug, key),
        tabs: [
          { key: 'access', label: 'Access', count: workspaces.length, build: () => accessPane(p) },
          { key: 'role', label: 'Role', build: () => rolePane(p) },
          { key: 'token', label: 'Token', build: () => tokenPane(p) },
        ],
      },
    });
    item.row.classList.add('cf-row');
    item.row.setAttribute('data-slug', p.slug);
    return item;
  }

  function groupNodes() {
    const admins = principals.filter((p) => isActive(p) && p.isAdmin);
    const members = principals.filter((p) => isActive(p) && !p.isAdmin);
    const revoked = principals.filter((p) => !isActive(p));
    if (!principals.length) return el('p', { class: 'muted' }, 'No members yet — use "+ New member" above to add one.');
    const lastRevoked = revoked.map((p) => p.revokedAt).sort().pop() ?? null;
    const defs = [
      { key: 'admins', title: 'Administrators', why: 'manage members, workspaces and the instance', dot: 'work', list: admins, open: true },
      { key: 'members', title: 'Members', why: 'read their workspaces, write where ticked', dot: '', list: members, open: true },
      { key: 'revoked', title: 'Revoked', why: 'the token no longer works', dot: 'crit', list: revoked, open: revokedOpen, right: lastRevoked ? `last: ${fmtDate(lastRevoked)}` : null },
    ];
    return defs.filter((g) => g.list.length).map((g) => {
      const node = rowGroup({
        key: g.key, title: g.title, count: g.list.length, why: g.why, dot: g.dot, right: g.right ?? null, open: g.open,
        rows: g.list.map(memberItem),
      });
      if (g.key === 'revoked') node.addEventListener('toggle', () => { revokedOpen = node.open === true; });
      return node;
    });
  }

  function stripTiles() {
    const active = principals.filter(isActive);
    const admins = activeAdmins();
    const revoked = principals.length - active.length;
    return [
      { key: 'members', label: 'Members', value: active.length, of: 'active', detail: `${plural(principals.length, 'member', 'members')} listed, revoked ones included` },
      {
        key: 'admins', label: 'Admins', value: admins.length, tone: admins.length <= 1 ? 'warn' : '',
        detail: admins.length <= 1 ? 'the last admin cannot be demoted or revoked' : 'manage members, workspaces and the instance',
      },
      { key: 'workspaces', label: 'Workspaces', value: workspaces.length, detail: workspaces.map((w) => w.slug).join(' · ') || 'none yet' },
      { key: 'revoked', label: 'Revoked', value: revoked, detail: 'kept in the list, folded: a revoked member\'s records keep their author' },
    ];
  }

  const summaryText = () => {
    const admins = activeAdmins().length;
    const active = principals.filter(isActive).length;
    return `${plural(admins, 'administrator', 'administrators')} · ${plural(active - admins, 'member', 'members')} · ${principals.length - active} revoked`;
  };

  function redraw() {
    replace(groupsSlot, groupNodes());
    replace(stripSlot, glance(stripTiles(), { label: 'Members at a glance' }));
    page?.setSummary('members', summaryText());
    if (refocus) {
      const { slug, sel } = refocus;
      refocus = null;
      const card = groupsSlot.querySelector(`[data-rc-card="${slug}"]`);
      card?.querySelector(sel)?.focus?.();
    }
  }

  // ---- "+ New member": a child card at the top of the list it creates into -------------------------------------------------

  let createOpen = false;
  function closeCreate() { createOpen = false; drawCreate(); }
  function drawCreate() {
    if (!createOpen) { replace(createSlot); return; }

    const slugInput = el('input', { type: 'text', class: 'mono', placeholder: 'alex', spellcheck: 'false' });
    const labelInput = el('input', { type: 'text', placeholder: 'Alex' });
    const asMember = el('input', { type: 'radio', name: 'mb-role', 'data-role': 'member', checked: true });
    const asAdmin = el('input', { type: 'radio', name: 'mb-role', 'data-role': 'admin' });
    const scope = ctx.getScope?.() ?? storedScope() ?? null;
    const scopeSlug = scopeWorkspace(scope) ?? ctx.state?.workspace ?? null;
    const ticks = new Map(workspaces.map((w) => [w.slug, el('input', { type: 'checkbox', checked: w.slug === scopeSlug, 'data-write-in': w.slug })]));
    const slugFieldNode = field('Slug', slugInput, { help: 'Lower case, permanent: it names the member in every record.' });
    const labelFieldNode = field('Label', labelInput);
    const line = (name, ...children) => el('div', { class: 'mb-line' }, el('span', { class: 'mb-lab' }, name), el('div', { class: 'mb-inline' }, children));

    const cc = createCard({
      title: '+ New member',
      submitLabel: 'Create member',
      fields: [
        slugFieldNode, labelFieldNode,
        line('Role',
          el('label', { class: 'check' }, asMember, el('b', {}, 'Member')),
          el('label', { class: 'check' }, asAdmin, el('b', {}, 'Administrator'))),
        line('May write in', workspaces.length
          ? workspaces.map((w) => el('label', { class: 'check' }, ticks.get(w.slug), el('span', { class: 'mono' }, w.slug)))
          : el('span', { class: 'muted small' }, 'There is no workspace yet.')),
        el('p', { class: 'field-help mb-after' }, 'The token is shown once, right after Create.'),
      ],
      onSubmit: async () => {
        fieldError(slugFieldNode, null);
        const slug = slugInput.value.trim();
        if (!SLUG_RE.test(slug)) {
          const err = 'Slug must be lowercase letters, digits and hyphens.';
          fieldError(slugFieldNode, err);
          throw new Error(err);
        }
        // POST /api/principals takes one workspace: the first ticked one goes with it; each further tick is one PUT, after the token
        // is on the page (the member exists from the POST on, and the token is shown once).
        const [first, ...more] = workspaces.filter((w) => ticks.get(w.slug).checked).map((w) => w.slug);
        let res;
        try {
          res = await api.post('/api/principals', {
            slug, label: labelInput.value.trim(),
            ...(first ? { workspace: first, canWrite: true } : {}),
            isAdmin: asAdmin.checked === true,
          });
        } catch (e) {
          routeFieldError(e, { bad_slug: slugFieldNode, exists: slugFieldNode });
          throw e;
        }
        principals.unshift(res.principal);
        closeCreate();
        redraw();
        showTokenPanel(res.principal.slug, res.token);
        const failed = [];
        for (const wsSlug of more) {
          try {
            Object.assign(res.principal, await api.put(`/api/workspaces/${wsSlug}/members/${slug}`, { canWrite: true }));
          } catch (e) {
            failed.push(`${wsSlug} (${friendlyMessage(e)})`);
          }
        }
        if (more.length) redraw();
        if (failed.length) replace(message, notice('critical', `${slug} was created and its token is above, but it could not be added to: ${failed.join('; ')}. Tick those on its Access tab.`));
      },
    });
    const card = childCard({
      kind: 'member', title: '+ New member', rest: 'a principal and its one token',
      actions: [el('button', { class: 'btn btn-small', type: 'button', 'data-act': 'cancel-create', onclick: closeCreate }, 'Cancel')],
      body: cc,
    });
    card.addEventListener('keydown', (ev) => { if (ev.key === 'Escape') { ev.stopPropagation(); closeCreate(); } });
    replace(createSlot, card);
    slugInput.focus?.();
  }

  // ---- The role ladder ---------------------------------------------------------------------------------------------------------

  function ladderBody() {
    return el('div', { class: 'surf mb-box mb-ladder' },
      toolsRow('what each standing may do'),
      el('dl', { class: 'ppr-brief' },
        el('dt', {}, 'Viewer'), el('dd', {}, 'A member of a workspace without "can write": reads its repos, work and memories.'),
        el('dt', {}, 'Member'), el('dd', {}, '"Can write": changes work items and memories there, runs the index.'),
        el('dt', {}, 'Maintainer'), el('dd', {}, 'Edits titles and bodies, re-homes memories, approves a stage or a release.'),
        el('dt', {}, 'Admin'), el('dd', {}, 'Everything, in every workspace, and this page.'),
        el('dt', { class: 'mb-no' }, 'Not shown'), el('dd', {}, 'Where Maintainer is set: this page offers only member and admin; the server console grants Maintainer.')));
  }

  function membersBody() {
    return el('div', { class: 'surf mb-box mb-members' },
      toolsRow('one line each · a row opens into the workspaces that member reaches, the role and the token'),
      message, createSlot, groupsSlot);
  }

  redraw();

  page = panelPage({
    ctx,
    key: PAGE_KEY,
    v2: true,
    header: {
      crumbs: [{ label: 'Members' }],
      title: 'Members',
      sub: 'Each member holds a personal bearer token; kaarne stores only its hash. Revoked members stay listed because their authored memories still carry their name. An administrator manages members, workspaces and the instance; a member reads the workspaces they belong to and writes where "can write" is ticked.',
      actions: [el('button', {
        class: 'btn btn-primary btn-small', type: 'button', 'data-act': 'new-member',
        onclick: () => { if (createOpen) return; createOpen = true; drawCreate(); },
      }, '+ New member')],
    },
    panels: [
      // the one-time token: a section card of its own above the stacks, drawn only while there is a token to show
      { id: 'token', title: 'Token', icon: 'warning', noHide: true, keepMounted: true, mount(body) { replace(body, tokenSlot); } },
      { id: 'members', title: 'Members', icon: 'group', keepMounted: true, mount(body) { replace(body, membersBody()); } },
      { id: 'ladder', title: 'The role ladder', icon: 'list', keepMounted: true, mount(body) { replace(body, ladderBody()); } },
    ],
    // TWO COLUMNS (style.css block CONFIGURE-STACKS): the token card across the top, Members the main stack, the
    // role ladder the side one, from a 1900 px window while the page is at least 1200 px wide; one column under that.
    columns: { top: ['token'], detail: ['ladder'], from: PAGE_WIDE_FROM_PX, minWidth: PAGE_STACKS_MIN_PX },
  });
  page.element.classList.add('members-page', 'ui-stacks-main-side');
  const bar = page.element.querySelector('.ui-panel-page-bar');
  page.element.insertBefore(stripSlot, bar);
  const section = tokenSection();
  if (section) section.hidden = true; // no token yet: the card is not drawn
  page.setSummary('members', summaryText());
  page.setSummary('ladder', 'viewer · member · maintainer · admin');
  return mountPage(container, page);
}
