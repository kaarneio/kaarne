// SPDX-License-Identifier: AGPL-3.0-or-later
// #/knowledge: "What we concluded lately". A reading page: the newest decisions,
// lessons and standing rules as cards, what an older memory gave way to, the
// journals and where the last sittings left off, so a person can catch up in a
// minute. It replaces the Knowledge section of groupOverview.js (two tiles and
// three link cards); Wiki and Explorer stay their own pages.
//
// Feeds, all of them served today:
//   /api/memories[?workspace=]            kind (the wire calls it `scope`), title,
//                                         author, createdAt, supersededBy
//   /api/memories?kind=session[&workspace=]  the sittings
//   /api/journals?workspace=              entryCount, lastEntryAt (one workspace only)
// Nothing here is invented: "this week" is the last 7 days of createdAt; a
// memory is "replaced this week" when the memory that replaced it was written in
// the last 7 days (the old row carries no replaced-at date, only the id of its
// successor); "standing rules" are the memories of kind preference.
//
// The page is a panelPage (web/ui/page.js): one panel per area, one toolbar icon
// per panel, all six icons distinct. A feed that fails shows its error in its own
// panel; the other panels still draw.

import { api } from '../api.js';
import { el, replace, fmtAgo, fmtDate, fmtCount, parseServerTime } from '../dom.js';
import { panelPage } from '../ui/page.js';
import { emptyState, errorNotice } from '../ui/states.js';
import { mountPage } from './workPagePanels.js';
import { pageScope, pickWorkspace } from './codeScope.js';

export const WEEK_MS = 7 * 24 * 60 * 60 * 1000;
export const CARDS_SHOWN = 4;
export const SITTINGS_SHOWN = 5;

// ms since epoch of a server timestamp, or null when there is none.
function timeOf(iso) {
  return iso ? parseServerTime(iso) : null;
}
const newestFirst = (a, b) => (timeOf(b.createdAt) ?? 0) - (timeOf(a.createdAt) ?? 0);

// The pure half, exported for the test: from the memory rows to what the panels show.
//   kinds[name] = { total, week, shown[] }  — live (not replaced) memories of that kind, newest first
//   replaced[]  = { oldTitle, newTitle, newId }  — a replacement written within the last 7 days
export function summarise(memories, now = Date.now()) {
  const since = now - WEEK_MS;
  const byId = new Map(memories.map((m) => [m.id, m]));
  const live = memories.filter((m) => !m.supersededBy).sort(newestFirst);
  const kinds = {};
  for (const [name, wire] of [['decisions', 'decision'], ['lessons', 'lesson'], ['rules', 'preference']]) {
    const rows = live.filter((m) => m.scope === wire);
    kinds[name] = { total: rows.length, week: rows.filter((m) => (timeOf(m.createdAt) ?? 0) >= since).length, shown: rows.slice(0, CARDS_SHOWN) };
  }
  const replaced = [];
  for (const old of memories.filter((m) => m.supersededBy)) {
    const successor = byId.get(old.supersededBy);
    if (successor && (timeOf(successor.createdAt) ?? 0) >= since) {
      replaced.push({ oldTitle: old.title, newTitle: successor.title, newId: successor.id, at: timeOf(successor.createdAt) });
    }
  }
  replaced.sort((a, b) => b.at - a.at);
  return { kinds, replaced };
}

export function weekSummary(week, total) {
  if (week > 0) return `${fmtCount(week)} this week`;
  return total > 0 ? `none this week · ${fmtCount(total)} in all` : 'none yet';
}

// What a card links to: the memory list (there is no page for one memory; the
// Memories tab of the search page lists them, newest first, the body opens in
// place).
const memoriesHref = (workspace) => `#/search?tab=memories${workspace ? `&workspace=${encodeURIComponent(workspace)}` : ''}`;

function memoryCard(row, kind, workspace) {
  const who = row.author ?? 'unknown author';
  const meta = kind === 'rules'
    ? `in force since ${fmtDate(row.createdAt)} · ${who}`
    : `${fmtAgo(row.createdAt)} · ${who}`;
  return el('a', { class: `know-card know-card-${kind}`, href: memoriesHref(workspace), title: row.title },
    el('div', { class: 'know-card-title' }, row.title),
    el('div', { class: 'know-card-meta muted small' }, meta));
}

function cardList(rows, kind, workspace, { total, noun, empty }) {
  if (!rows.length) return emptyState({ text: empty });
  return el('div', { class: 'know-list' },
    rows.map((r) => memoryCard(r, kind, workspace)),
    total > rows.length
      ? el('a', { class: 'know-more small', href: memoriesHref(workspace) }, `all ${fmtCount(total)} ${noun} →`)
      : null);
}

const settled = (promise) => promise.then((value) => ({ value }), (error) => ({ error }));

export async function render(container, ctx) {
  // The workspace is the scope's. Memories and sittings read every workspace under All;
  // the journals panel (a journal belongs to one workspace) offers one button per workspace there.
  const { workspace } = pageScope(ctx);
  const wsQuery = workspace ? `workspace=${encodeURIComponent(workspace)}` : '';
  const [memFeed, sitFeed, jrnFeed] = await Promise.all([
    settled(api.get(`/api/memories${wsQuery ? `?${wsQuery}` : ''}`)),
    settled(api.get(`/api/memories?kind=session${wsQuery ? `&${wsQuery}` : ''}`)),
    workspace ? settled(api.get(`/api/journals?workspace=${encodeURIComponent(workspace)}`)) : Promise.resolve({ value: null }),
  ]);

  const memories = memFeed.value ?? [];
  const sittings = [...(sitFeed.value ?? [])].sort(newestFirst);
  const journals = jrnFeed.value ? [...(jrnFeed.value.journals ?? [])].sort((a, b) => (timeOf(b.lastEntryAt) ?? 0) - (timeOf(a.lastEntryAt) ?? 0)) : null;
  const { kinds, replaced } = summarise(memories);
  const since = Date.now() - WEEK_MS;

  const countsText = [
    memFeed.error ? null : `${fmtCount(memories.length)} memor${memories.length === 1 ? 'y' : 'ies'}`,
    journals ? `${fmtCount(journals.length)} journal${journals.length === 1 ? '' : 's'}` : null,
  ].filter(Boolean).join(' · ');

  const column = (kind, noun, empty) => (body) => {
    replace(body, memFeed.error ? errorNotice(memFeed.error) : cardList(kinds[kind].shown, kind, workspace, { total: kinds[kind].total, noun, empty }));
    return undefined;
  };

  const panels = [
    { id: 'decisions', title: 'Decisions', icon: 'check', mount: column('decisions', 'decisions', 'No decisions recorded yet.') },
    { id: 'lessons', title: 'Lessons', icon: 'warning', mount: column('lessons', 'lessons', 'No lessons recorded yet.') },
    { id: 'rules', title: 'Standing rules', icon: 'flag', mount: column('rules', 'preferences', 'No standing rules recorded yet.') },
    {
      id: 'replaced', title: 'Replaced this week', icon: 'history',
      mount(body) {
        if (memFeed.error) { replace(body, errorNotice(memFeed.error)); return undefined; }
        replace(body, replaced.length
          ? el('div', { class: 'know-list surf' }, replaced.map((r) => el('a', { class: 'know-replaced', href: memoriesHref(workspace), title: `${r.oldTitle} → ${r.newTitle}` },
            el('s', { class: 'muted' }, r.oldTitle), ' → ', el('b', {}, r.newTitle))))
          : emptyState({ text: 'Nothing was replaced this week.' }));
        return undefined;
      },
    },
    {
      id: 'journals', title: 'Journals', icon: 'clipboard',
      mount(body) {
        if (!workspace) {
          pickWorkspace(ctx, { text: 'Pick a workspace to see its journals — a journal belongs to one workspace.' }).then((node) => replace(body, node));
          return undefined;
        }
        if (jrnFeed.error) { replace(body, errorNotice(jrnFeed.error)); return undefined; }
        replace(body, journals.length
          ? el('div', { class: 'know-list surf' },
            journals.map((j) => el('a', { class: 'know-journal', href: `#/journals/${encodeURIComponent(j.journalId)}?workspace=${encodeURIComponent(workspace)}` },
              el('span', { class: 'know-journal-title' }, j.title),
              el('span', { class: 'muted small' }, `${fmtCount(j.entryCount)} ${j.entryCount === 1 ? 'entry' : 'entries'} · ${j.lastEntryAt ? `last ${fmtAgo(j.lastEntryAt)}` : 'no entries yet'}`))),
            el('a', { class: 'know-more small', href: '#/journals' }, 'all journals →'))
          : emptyState({ text: 'No journals yet — an agent creates one via journal(action="create").' }));
        return undefined;
      },
    },
    {
      id: 'sittings', title: 'Last sittings', icon: 'group', summaryCollapsedOnly: true,
      mount(body) {
        if (sitFeed.error) { replace(body, errorNotice(sitFeed.error)); return undefined; }
        replace(body, sittings.length
          ? el('div', { class: 'know-list surf' },
            sittings.slice(0, SITTINGS_SHOWN).map((s) => el('a', { class: 'know-journal', href: `#/sessions/${encodeURIComponent(s.id)}` },
              el('span', { class: 'know-journal-title' }, s.title),
              el('span', { class: 'muted small' }, `${fmtAgo(s.createdAt)} · ${s.author ?? 'unknown author'}`))),
            el('a', { class: 'know-more small', href: '#/sessions' }, `all ${fmtCount(sittings.length)} sittings →`))
          : emptyState({ text: 'No sittings recorded yet.' }));
        return undefined;
      },
    },
  ];

  const page = panelPage({
    ctx, key: 'knowledge',
    header: {
      title: 'Knowledge',
      sub: `What we concluded lately: the newest decisions, lessons and standing rules${countsText ? ` · ${countsText}` : ''}`,
    },
    panels,
    defaults: { sittings: 'collapsed' },
    v2: true, // the content card system (style.css V2-BASE)
  });
  page.element.classList.add('know-page');

  if (!memFeed.error) {
    page.setSummary('decisions', weekSummary(kinds.decisions.week, kinds.decisions.total));
    page.setSummary('lessons', weekSummary(kinds.lessons.week, kinds.lessons.total));
    page.setSummary('rules', 'preferences in force');
    if (kinds.rules.total > 0) page.setBadge('rules', { tone: 'info', count: kinds.rules.total });
    page.setSummary('replaced', 'an older memory gave way to a newer one');
    if (replaced.length) page.setBadge('replaced', { tone: 'info', count: replaced.length });
  }
  if (journals) {
    const fresh = journals.filter((j) => (timeOf(j.lastEntryAt) ?? 0) >= since).length;
    page.setSummary('journals', fresh ? `${fresh} with new entries this week` : 'no new entries this week');
  }
  if (!sitFeed.error) {
    const newest = sittings[0];
    const week = sittings.filter((s) => (timeOf(s.createdAt) ?? 0) >= since).length;
    page.setSummary('sittings', newest
      ? `${week} this week · newest: “${newest.title}”, ${fmtAgo(newest.createdAt)}`
      : 'none yet');
  }
  return mountPage(container, page);
}
