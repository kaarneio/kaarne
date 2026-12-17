// SPDX-License-Identifier: AGPL-3.0-or-later
// The Settings landing — it is a panelPage (web/ui/page.js), one panel per section,
// one toolbar button per panel, in the order of the three tiers:
// Instance (Endpoints, Harnesses, Members/workspaces/devices), Me —
// the Workspace tier MOVED to the workspace page's Agents panel
// (#/workspaces/:slug) — plus the
// "This machine" placeholder (not a fake surface, just honestly not
// built yet: the runner-as-kaarned-role topology it needs doesn't exist in this
// codebase). The tier is the first word of each panel's summary line
// ("Instance · 3 endpoints · 1 failing"), and the page sub-title names them.
//
// Admin gating as the pre-split page had for the whole thing: non-admins see ONLY
// the Me panel (their own preference, never privileged) — drawn as the page's one
// always-open panel, with no toolbar button, since there is nothing else to switch to.
//
// Each panel's body is the section module's own render (endpoints.js, harnesses.js,
// devices.js, workspace.js, me.js), mounted when the panel is first opened (a collapsed
// panel costs no request) and kept when it is collapsed. A section that fails to load
// shows its own error in its own panel; the others still draw.
//
// Endpoints are instance-level and shared by the Endpoints panel itself AND the
// Workspace panel (role-default/agent-profile endpoint pickers) AND the Me panel
// (session-default picker) — fetched once here and passed down, not re-fetched per
// panel. The Endpoints badge (how many endpoints' LAST probe failed) is painted from
// that one fetch at page load, and follows every probe / edit / create / delete after.

import { api, friendlyMessage } from '../../api.js';
import { el, replace, notice } from '../../dom.js';
import { panelPage } from '../../ui/page.js';
import { titledSection } from './subPanel.js';
import { loading } from '../../ui/states.js';
import { renderIndexing } from './indexing.js';
import { renderReaping } from './reaping.js';
import { renderStorageBackup } from './storageBackup.js'; // The Storage panel
import { renderGateBuild } from './gateBuild.js';
import { renderMachine } from './machine.js'; // The read-only paths
import { renderLocalModels } from './localModels.js'; // The read-only Local models panel
import { mountPage } from '../workPagePanels.js';
import { renderEndpoints, endpointsSummary } from './endpoints.js';
import { renderHarnesses } from './harnesses.js';
import { renderDevices } from './devices.js';
import { renderRemoteAccess } from './remoteAccess.js';
import { renderSessionMaintenance } from './sessionMaintenance.js';
import { renderChannelAdmin } from './channelAdmin.js';
import { renderMeSettings } from './me.js';

// "Instance · …" / "Workspace · …" / "Me · …": the tier is the heading of the summary.
export const tierSummary = (tier, text) => `${tier} · ${text}`;

// The Endpoints panel's summary and badge for a probe tally ({count, failing}).
export function endpointsPanelState({ count, failing }) {
  const summary = tierSummary('Instance', `${count} endpoint${count === 1 ? '' : 's'}${failing ? ` · ${failing} failing` : ''}`);
  return { summary, badge: failing ? { tone: 'critical', count: failing, label: 'failing' } : null };
}

export async function render(container, ctx) {
  const isAdmin = !!ctx.state?.me?.isAdmin;

  // Shared endpoint list: fetched once, on first need (the page start for an admin).
  let endpoints = [];
  let endpointsLoaded = false;
  let endpointsRequest = null;
  function ensureEndpoints() {
    endpointsRequest ??= api.get('/api/endpoints').then((rows) => {
      endpoints = rows;
      endpointsLoaded = true;
      paintEndpoints(endpointsSummary(endpoints));
      return endpoints;
    }, () => {
      endpoints = [];
      return endpoints;
    });
    return endpointsRequest;
  }

  let page = null;
  function paintEndpoints(tally) {
    if (!page) return;
    const { summary, badge } = endpointsPanelState(tally);
    page.setSummary('endpoints', summary);
    page.setBadge('endpoints', badge);
  }
  // Runs a section's async render into a panel body; its own failure stays in its panel.
  function fill(body, work) {
    replace(body, loading());
    Promise.resolve().then(work).catch((e) => replace(body, notice('critical', friendlyMessage(e))));
  }

  // ---- Instance: Endpoints ------------------------------------------------

  let endpointsUi = null;      // { openCreate } once the list is drawn
  let createRequested = false; // "+ New" pressed before the panel was drawn
  const newEndpointButton = el('button', { class: 'btn btn-small', type: 'button' }, '+ New');
  newEndpointButton.addEventListener('click', () => {
    page.layout.set('endpoints', 'expanded');
    if (endpointsUi?.openCreate) endpointsUi.openCreate();
    else createRequested = true;
  });
  function mountEndpoints(body) {
    fill(body, async () => {
      await ensureEndpoints();
      const result = await renderEndpoints(body, ctx, {
        endpoints: endpointsLoaded ? endpoints : null,
        ownNewButton: false,
        onChange: (next) => { endpoints = next; },
        onSummary: paintEndpoints,
      });
      if (result?.endpoints) endpoints = result.endpoints;
      endpointsUi = result;
      if (createRequested && result?.openCreate) { createRequested = false; result.openCreate(); }
    });
  }

  // ---- Instance: Harnesses ------------------------------------------------

  function mountHarnesses(body) {
    fill(body, () => renderHarnesses(body));
  }

  // ---- Instance: Gate & build ----
  // The running-session caps (moved here from Harnesses) and the build knobs (concurrency,
  // gate slots, worktree cap, disk budget, census) — the "Gate & build"
  // section. Admin only; its summary is painted from the cards' own GETs.

  function mountGate(body) {
    fill(body, () => renderGateBuild(body, {
      onSummary: (text) => page?.setSummary('gate', tierSummary('Instance', text)),
    }));
  }

  // ---- Instance: Indexing ---------------

  function mountIndexing(body) {
    fill(body, () => renderIndexing(body));
  }

  // ---- Instance: Reaping -------------------
  // The reaping schedule; admin only (the whole panel is in the admin list below). Its
  // summary line is painted from the card's own GET once the panel is first opened.

  function mountReaping(body) {
    fill(body, () => renderReaping(body, {
      onSummary: (text) => page?.setSummary('reaping', tierSummary('Instance', text)),
    }));
  }

  // ---- Instance: Members, workspaces & devices ----------------------------

  function mountMembers(body) {
    const devicesHost = el('div', {}); // Admin only; renders nothing for anyone else
    const remoteAccessHost = el('div', {}); // Admin only; sits directly above the devices
    // Admin only. Its list walks worktree / build-dir sizes
    // on the daemon, so it fills in by itself.
    const maintenanceHost = el('div', {});
    // Members/Workspaces are their own full standalone pages (member create/token panel,
    // workspace create/repo-list) — the routing peers them with
    // endpoints/harnesses under #/settings/:section, reached here via a link-card rather
    // than re-embedded inline.
    const linksCard = titledSection({
      key: 'members-links', title: 'Members & workspaces',
      body: [
      el('p', { class: 'field-help' }, 'Team membership and the set of workspaces themselves are instance-wide, same as endpoints.'),
      el('div', { class: 'chip-row' },
        el('a', { class: 'btn btn-small', href: '#/settings/members' }, 'Members →'),
        el('a', { class: 'btn btn-small', href: '#/settings/workspaces' }, 'Workspaces →'),
        // The Workspace tier moved to the workspace page.
        ctx.state?.workspace
          ? el('a', { class: 'btn btn-small', href: `#/workspaces/${encodeURIComponent(ctx.state.workspace)}` }, 'Workspace page →')
          : null)],
    });
    const channelsHost = el('div', {}); // Admin only; renders nothing for anyone else
    replace(body, linksCard, devicesHost, maintenanceHost);
    body.insertBefore(channelsHost, devicesHost); // channels sit between the links and the devices
    body.insertBefore(remoteAccessHost, devicesHost); // The remote-access card sits directly above the devices
    renderChannelAdmin(channelsHost, ctx).catch((e) => replace(channelsHost, notice('critical', friendlyMessage(e))));
    renderRemoteAccess(remoteAccessHost, ctx, {
      onSummary: (text) => page?.setSummary('members', tierSummary('Instance', `team, workspaces, paired phones and stale sessions · ${text}`)),
    }).catch((e) => replace(remoteAccessHost, notice('critical', friendlyMessage(e))));
    renderDevices(devicesHost, ctx).catch((e) => replace(devicesHost, notice('critical', friendlyMessage(e))));
    renderSessionMaintenance(maintenanceHost, ctx).catch(() => {});
  }

  // ---- Workspace tier: moved ----------------
  //
  // Role defaults, agent profiles and the workspace's session default now live in the
  // Agents panel of the workspace page (#/workspaces/:slug, views/workspace.js, which mounts
  // settings/workspace.js's renderWorkspaceSettings). Settings keeps Instance + Me; the
  // Members panel below links to the current workspace's page.

  // ---- Me -------------------------------------------------------------------

  function mountMe(body) {
    fill(body, async () => {
      const meHost = el('div', {});
      replace(body, meHost);
      await ensureEndpoints();
      await renderMeSettings(meHost, ctx, endpoints);
    });
  }

  // ---- This machine: the paths, read-only ---------------------
  // The gate lock directory and the build / cache / worktrees roots with their source
  // (GET /api/instance/machine, admin). Nothing editable: the command line keeps them. The
  // rest of "this machine" (runner role, checkout paths) stays honestly not built yet.

  function mountMachine(body) {
    fill(body, () => renderMachine(body, {
      onSummary: (text) => page?.setSummary('machine', tierSummary('Instance', text)),
    }));
  }

  // The Local models panel, admin only (it is only in the admin list below); GET-only, it never starts or downloads.
  function mountLocalModels(body) {
    fill(body, () => renderLocalModels(body, {
      isAdmin,
      onSummary: (text) => page?.setSummary('local-models', text),
    }));
  }

  // The database backup card — GET /api/storage/backup (any signed-in principal);
  // the form is admin-only (PUT and Back up now are admin + loopback on the server), the command line is admin-only.
  function mountStorage(body) {
    fill(body, () => renderStorageBackup(body, {
      onSummary: (text) => page?.setSummary('storage', tierSummary('Instance', text)),
    }));
  }

  const meDef = { id: 'me', title: 'Me', icon: 'person', keepMounted: true, mount: mountMe };
  const panels = isAdmin
    ? [
      { id: 'endpoints', title: 'Endpoints', icon: 'hub', keepMounted: true, actions: newEndpointButton, mount: mountEndpoints },
      { id: 'local-models', title: 'Local models', icon: 'memory', keepMounted: true, mount: mountLocalModels },
      { id: 'harnesses', title: 'Harnesses', icon: 'terminal', keepMounted: true, mount: mountHarnesses },
      { id: 'gate', title: 'Gate & build', icon: 'settings', keepMounted: true, mount: mountGate },
      { id: 'members', title: 'Members, workspaces & devices', icon: 'group', keepMounted: true, mount: mountMembers },
      { id: 'indexing', title: 'Indexing', icon: 'search', keepMounted: true, mount: mountIndexing },
      { id: 'reaping', title: 'Reaping', icon: 'history', keepMounted: true, mount: mountReaping },
      { id: 'storage', title: 'Storage', icon: 'dashboard', keepMounted: true, mount: mountStorage },
      meDef,
      { id: 'machine', title: 'This machine', icon: 'dashboard', keepMounted: true, mount: mountMachine },
    ]
    // Nothing to switch to: the one panel is always drawn, with no toolbar button.
    : [{ ...meDef, noHide: true }];

  // The page opts into the card ladder — panelPage({ v2: true }) puts
  // 'ui-panel-page cards-v2 cards-v3' on its root; every section below draws leaf cards.
  page = panelPage({
    ctx, key: 'settings', v2: true,
    header: {
      title: 'Settings',
      sub: isAdmin
        ? 'Instance · Me — endpoints, connection health, session caps, indexing, reaping, devices, and your own defaults. Per-workspace routing and agent profiles live on the workspace page.'
        : 'Your own session-launch defaults and theme.',
    },
    panels,
    defaults: isAdmin ? { 'local-models': 'collapsed', harnesses: 'collapsed', gate: 'collapsed', members: 'collapsed', indexing: 'collapsed', reaping: 'collapsed', storage: 'collapsed', me: 'collapsed', machine: 'collapsed' } : {},
  });

  if (isAdmin) {
    page.setSummary('endpoints', tierSummary('Instance', 'the model servers kaarne can talk to'));
    page.setSummary('local-models', 'Local models · hosts and models on this device');
    page.setSummary('harnesses', tierSummary('Instance', 'the agent harnesses and the default harness'));
    page.setSummary('gate', tierSummary('Instance', 'running-session caps, build concurrency, disk budget, census'));
    page.setSummary('members', tierSummary('Instance', 'team, workspaces, paired phones and stale sessions'));
    page.setSummary('indexing', tierSummary('Instance', 'directory walk depth ceiling and walk budget'));
    page.setSummary('reaping', tierSummary('Instance', 'worktree and build reaping, run interval'));
    page.setSummary('storage', tierSummary('Instance', 'database backups: timer, copies kept, command'));
    page.setSummary('me', tierSummary('Me', 'my session default, theme, stale threshold'));
    page.setSummary('machine', tierSummary('Instance', 'gate lock and build / cache / worktree roots, read-only'));
  } else {
    page.setSummary('me', tierSummary('Me', 'my session default, theme, stale threshold'));
  }

  page.element.classList.add('st-page'); // the page-rule scope of the settings block in style.css
  const teardown = mountPage(container, page);
  // The Endpoints badge is the one thing a person must see without opening a panel.
  if (isAdmin) await ensureEndpoints();
  return teardown;
}
