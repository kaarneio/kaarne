// SPDX-License-Identifier: AGPL-3.0-or-later
// #/code: "Can I trust the index". The page answers one question: is what Kaarne knows about the code
// still true? Four tiles, one card per repository with its freshness and its repair switch,
// the languages, and the three code pages with one live number each. It replaces the Code
// section of groupOverview.js (three tiles, one an honest "no data", and three link cards).
//
// Feeds, all of them served today:
//   /api/freshness?workspace=              per repository: changed / missing / dirty (edited, not
//                                          yet indexed), autoRepair, tracked, localRoot
//   /api/workspaces/:slug/repos            per repository: files, symbols, lastIngest
//   /api/workspaces/:slug/code-stats       totalFiles, healthyFiles, byLanguage — for the
//                                          WORKSPACE AS A WHOLE, not split per repository: the
//                                          "Read without errors" tile and the Languages panel
//                                          say so, and the repository cards do not show it
//   /api/jobs                              what is being indexed right now (instance-wide; only
//                                          the jobs of this workspace's repositories are counted)
//   /api/repos/:id/tree                    the folder map: the indexed
//                                          paths of one repository, PATHS ONLY (no sizes), so a block's weight
//                                          is its FILE COUNT (block size =
//                                          number of files). One fetch per repository, made when the map
//                                          panel is drawn; a repository whose tree fails says so on its card.
//                                          The amber "changed" marks per folder are NOT drawn: no feed
//                                          says which folder holds changed files (freshness is per repository).
// Lines of code: the repos feed carries "lines" per
//                                          repository (the sum of the per-file line counts the indexer stores at index
//                                          time; null while no file has one) and the tree carries "lineCounts" {path: n},
//                                          sparse (a file with no count — binary, or not re-indexed since v99 — is absent).
//                                          The "Lines of code" panel is drawn only when at least one repository reports a
//                                          sum; repositories without one are named as "not counted yet", never drawn as 0.
//                                          The folder map gets a "files | lines" switch when any repository has counts.
// "Which files could not be read" is NOT served (only the count is) and is left out — nothing
// on this page is drawn from data Kaarne does not record.
//
// The repair switch is the auto-repair toggle of views/freshness.js (PATCH /api/repos/:id, admin
// only; anyone else sees the state). There is no "re-index now" route, so a repository that is
// behind shows the same honest instruction freshness.js shows: ask your agent.

import { api, friendlyMessage, explorerHref } from '../api.js';
import { el, replace, fmtAgo, fmtCount, copyButton, notice } from '../dom.js';
import { card, statTile, stateCard } from '../ui/card.js';
import { chip } from '../ui/chips.js';
import { panelPage, pageHeader, CARDS_V2_CLASSES } from '../ui/page.js';
import { emptyState, errorNotice } from '../ui/states.js';
import { mountPage } from './workPagePanels.js';
import { pageScope, pickWorkspace } from './codeScope.js';
import { FRESHNESS_MAINTAINERS_TEXT, isRefused } from './freshness.js';

const LANGUAGE_NAMES = {
  cpp: 'C++', c: 'C', csharp: 'C#', javascript: 'JavaScript', js: 'JavaScript', typescript: 'TypeScript', ts: 'TypeScript',
  python: 'Python', py: 'Python', markdown: 'Markdown', md: 'Markdown', gdscript: 'GDScript', json: 'JSON', html: 'HTML', css: 'CSS',
};
export const LANGUAGES_SHOWN = 4;

const behindOf = (f) => (f?.changedCount ?? 0) + (f?.missingCount ?? 0) + (f?.dirtyCount ?? 0);
const percent = (part, whole) => (whole > 0 ? Math.round((part / whole) * 100) : 0);
const plural = (n, one, many) => `${fmtCount(n)} ${n === 1 ? one : many}`;
const settled = (promise) => promise.then((value) => ({ value }), (error) => ({ error }));

// The pure half, exported for the test.
//
// repositories(freshness, repos, jobs, workspace) -> one row per repository:
//   { repoId, name, repoPath, behind, changed, missing, edited, autoRepair, localRoot, files, symbols,
//     lastIngestAt, job }  — freshness is the spine (it knows which repositories are tracked); the repos
//   rows add files / symbols / lastIngest; a job is matched by the repository's path or key.
export function repositories(freshness, repos, jobs, workspace) {
  const byId = new Map((repos ?? []).map((r) => [r.id, r]));
  const rows = (freshness?.repos ?? []).map((f) => {
    const r = byId.get(f.repoId) ?? null;
    const keys = new Set([f.repo, r?.repoKey, r && workspace ? `${workspace}/${r.repoKey}` : null].filter(Boolean));
    return {
      repoId: f.repoId, name: f.label || r?.label || f.repo, repoPath: f.repo,
      behind: behindOf(f), changed: f.changedCount ?? 0, missing: f.missingCount ?? 0, edited: f.dirtyCount ?? 0,
      autoRepair: Boolean(f.autoRepair), localRoot: f.localRoot ?? null, tracked: f.tracked ?? null,
      files: r?.files ?? null, symbols: r?.symbols ?? null, lastIngestAt: r?.lastIngest?.at ?? null,
      lines: Number.isFinite(r?.lines) ? r.lines : null,
      contentProfile: r?.contentProfile ?? null,
      job: (jobs ?? []).find((j) => j.repo && keys.has(j.repo)) ?? null,
    };
  });
  return rows;
}

// What a repository holds — code or documents — is a LABEL on its card, never a
// switch for anything the daemon does. The repos feed carries contentProfile {profile, reasons, setByHand, guessedProfile}
// (null until the detector has guessed): the badge says the profile, the tooltip says "Guessed" and the reasons, or "Set by
// hand" with the guess and its reasons beside it. contentProfileBadge(cp) -> { text, tone, title } | null.
export function contentProfileBadge(cp) {
  if (!cp || (cp.profile !== 'code' && cp.profile !== 'documents')) return null;
  const reasons = Array.isArray(cp.reasons) ? cp.reasons.filter((x) => typeof x === 'string' && x) : [];
  const because = reasons.length ? ` ${reasons.join(' ')}` : '';
  if (cp.setByHand) {
    const guess = cp.guessedProfile ? `Kaarne guessed ${cp.guessedProfile}.${because}` : 'Kaarne has no guess for it yet.';
    return { text: `${cp.profile} · set by hand`, tone: 'info', title: `Set by hand by a maintainer. ${guess}` };
  }
  return { text: cp.profile, tone: 'neutral', title: `Guessed.${because}` };
}

// The card's first link follows the profile. The seam is this table: one entry per profile, a
// function from the row to { href, text }, or null while that profile's page is not wired (then the Explorer, which is
// where every card led before). The documents page (views/docs.js) is the documents target; nothing else reads the profile.
export const FIRST_LINK_TARGETS = {
  code: (row) => ({ href: `#/repos/${row.repoId}/browse`, text: 'Open in the Explorer' }),
  documents: (row) => ({ href: `#/docs?repo=${row.repoId}`, text: 'Browse documents' }),
};
// Every card also offers the documents page: the profile is a label, never a switch, so a code repository's notes and a
// documents repository's index are one click either way. The card's FIRST link is firstLinkFor(row); the second is the other one.
export function secondLinkFor(row) {
  const first = firstLinkFor(row);
  return first.href.startsWith('#/docs')
    ? { href: `#/repos/${row.repoId}/browse`, text: 'Open in the Explorer' }
    : { href: `#/docs?repo=${row.repoId}`, text: 'Browse documents' };
}
export function firstLinkFor(row, targets = FIRST_LINK_TARGETS) {
  const wired = targets[row.contentProfile?.profile];
  return (wired ? wired(row) : null) ?? { href: `#/repos/${row.repoId}/browse`, text: 'Open in the Explorer' };
}

// The Languages panel's rows: the named languages by share of files, the rest (and the files with no
// language) as "Other". Shares are of totalFiles, so the rows add up to 100 %.
export function languageRows(stats) {
  if (!stats || !(stats.totalFiles > 0)) return [];
  const named = (stats.byLanguage ?? []).filter((l) => l.language).sort((a, b) => b.files - a.files);
  const top = named.slice(0, LANGUAGES_SHOWN - 1);
  const shown = top.reduce((n, l) => n + l.files, 0);
  const rows = top.map((l) => ({ name: LANGUAGE_NAMES[l.language] ?? l.language, files: l.files, pct: percent(l.files, stats.totalFiles) }));
  const other = stats.totalFiles - shown;
  if (other > 0) rows.push({ name: 'Other', files: other, pct: percent(other, stats.totalFiles) });
  return rows;
}

// A line count, k-suffixed: 840, 1.2 k, 212 k, 1.2 M. Never rounds a non-zero count to "0".
export function fmtLines(n) {
  if (!Number.isFinite(n) || n < 0) return '—';
  const sig = (value, unit) => `${value >= 10 ? Math.round(value) : Math.round(value * 10) / 10} ${unit}`;
  if (n < 1000) return String(Math.round(n));
  if (n < 999500) return sig(n / 1000, 'k');
  return sig(n / 1e6, 'M');
}

// The Lines of code panel's rows: one per repository that reports a sum, the largest first; `pct` is the bar width as a
// share of the largest (the biggest repository is drawn full). `uncounted` names the repositories with no sum —
// they get no bar: no count is not zero lines.
export function linesRows(rows) {
  const counted = (rows ?? []).filter((r) => r.lines != null).sort((a, b) => b.lines - a.lines || (a.name < b.name ? -1 : a.name > b.name ? 1 : 0));
  const widest = counted.length ? counted[0].lines : 0;
  return {
    rows: counted.map((r) => ({ repoId: r.repoId, name: r.name, lines: r.lines, pct: r.lines > 0 ? Math.max(1, Math.round((r.lines / widest) * 100)) : 0 })),
    uncounted: (rows ?? []).filter((r) => r.lines == null).map((r) => r.name),
  };
}

export const MAP_BLOCKS = 9;
export const MAP_OTHER = 'other';

// The folder map's blocks, one per top-level folder of a repository, from the tree's flat path list.
//   folderBlocks(paths, { maxBlocks, metric, lineCounts }) -> [{ name, files, weight, share, lines?, other?, folded? }]
// metric 'files' (default): a block weighs its file count. metric 'lines': it weighs the lines of its files, taken from
// `lineCounts` {path: n} (the tree route's sparse map — a file with no count weighs nothing and a folder with no counted
// line gets no block; the files at the root and the folded tail still go into "other"); `lines` is then on every block.
// The folders are sorted by weight (ties by name); only the first `maxBlocks` stay, the tail is folded into "other"
// together with the files that sit at the repository root (no folder). "other" is always the last block
// and appears only when it holds something; `folded` is the number of folders that went into it.
// share = weight / all weight, so the shares add up to 1; nothing at all to weigh gives no blocks. One pass over the paths
// and one entry per top-level folder: nothing is built per file.
export function folderBlocks(paths, { maxBlocks = MAP_BLOCKS, metric = 'files', lineCounts = null } = {}) {
  const list = Array.isArray(paths) ? paths : [];
  const byLines = metric === 'lines';
  const linesOf = (path) => { const n = lineCounts?.[path]; return Number.isFinite(n) && n > 0 ? n : 0; };
  const weightOf = byLines ? linesOf : () => 1;
  const folderStats = new Map();
  let total = 0;
  const root = { files: 0, weight: 0 };
  for (const path of list) {
    const text = String(path);
    const weight = weightOf(path);
    total += weight;
    const slash = text.indexOf('/');
    const bucket = slash <= 0 ? root : (folderStats.get(text.slice(0, slash)) ?? folderStats.set(text.slice(0, slash), { files: 0, weight: 0 }).get(text.slice(0, slash)));
    bucket.files += 1;
    bucket.weight += weight;
  }
  if (!(total > 0)) return [];
  const withLines = (b) => (byLines ? { lines: b.weight } : {});
  const folders = [...folderStats].map(([name, s]) => ({ name, files: s.files, weight: s.weight })).filter((f) => f.weight > 0)
    .sort((a, b) => b.weight - a.weight || (a.name < b.name ? -1 : a.name > b.name ? 1 : 0));
  const keep = Math.max(1, Math.floor(maxBlocks));
  const shown = folders.slice(0, keep);
  const tail = folders.slice(keep);
  const other = { files: root.files + tail.reduce((n, f) => n + f.files, 0), weight: root.weight + tail.reduce((n, f) => n + f.weight, 0) };
  const blocks = shown.map((f) => ({ name: f.name, files: f.files, weight: f.weight, share: f.weight / total, ...withLines(f) }));
  if (other.weight > 0) blocks.push({ name: MAP_OTHER, files: other.files, weight: other.weight, share: other.weight / total, ...withLines(other), other: true, folded: tail.length });
  return blocks;
}

function jobText(job, name) {
  return `${name}: ${Math.round((job.progress ?? 0) * 100)} % through`;
}

export async function render(container, ctx) {
  // The workspace is the scope's; under All the page offers one button per workspace.
  // A repo scope narrows the repository cards (and the tiles that add them up) to that repository.
  const { workspace, repoPath } = pageScope(ctx);
  if (!workspace) {
    // Not on panelPage here, so the page's own root carries the card-system classes.
    replace(container, el('div', { class: `${CARDS_V2_CLASSES} code-page-pick` },
      pageHeader(ctx, { title: 'Code', sub: 'Can I trust the index? The index is per workspace.' }),
      await pickWorkspace(ctx, { text: 'Pick a workspace — freshness and the languages are per workspace.' })));
    return undefined;
  }
  const isAdmin = Boolean(ctx.state.me?.isAdmin);
  const ws = encodeURIComponent(workspace);
  const [fresh, repoFeed, stats, jobFeed] = await Promise.all([
    settled(api.get(`/api/freshness?workspace=${ws}`)),
    settled(api.get(`/api/workspaces/${ws}/repos`)),
    settled(api.get(`/api/workspaces/${ws}/code-stats`)),
    settled(api.get('/api/jobs')),
  ]);

  const allRows = repositories(fresh.value, repoFeed.value, jobFeed.value, workspace);
  const rows = repoPath ? allRows.filter((r) => r.repoPath === repoPath) : allRows;
  const behindRows = rows.filter((r) => r.behind > 0);
  const filesBehind = rows.reduce((n, r) => n + r.behind, 0);
  const jobs = rows.filter((r) => r.job);
  const langRows = languageRows(stats.value);
  const loc = linesRows(rows);
  const hasLines = loc.rows.length > 0;

  // --- the tiles ---------------------------------------------------------------------------------
  const tiles = [];
  if (fresh.error) {
    tiles.push(statTile('Repositories fresh', '—', 'freshness is unavailable'), statTile('Files behind', '—', 'freshness is unavailable'));
  } else if (!rows.length) {
    tiles.push(statTile('Repositories fresh', '—', 'no repository in this workspace yet'), statTile('Files behind', '—', 'no repository in this workspace yet'));
  } else {
    const freshTile = statTile('Repositories fresh', `${rows.length - behindRows.length} of ${rows.length}`,
      behindRows.length ? `${behindRows.map((r) => r.name).join(', ')} ${behindRows.length === 1 ? 'is' : 'are'} behind` : 'every repository is up to date');
    if (behindRows.length) freshTile.classList.add('code-hero-needs');
    tiles.push(freshTile, statTile('Files behind', fmtCount(filesBehind), 'changed, missing or edited'));
  }
  if (stats.error) tiles.push(statTile('Read without errors', '—', 'code-stats is unavailable'));
  else if (!stats.value || !(stats.value.totalFiles > 0)) tiles.push(statTile('Read without errors', '—', 'nothing indexed yet in this workspace'));
  else {
    tiles.push(statTile('Read without errors', `${percent(stats.value.healthyFiles, stats.value.totalFiles)} %`,
      `${fmtCount(stats.value.healthyFiles)} of ${fmtCount(stats.value.totalFiles)} files · whole workspace, not per repository`));
  }
  if (jobFeed.error) tiles.push(statTile('Indexing now', '—', 'jobs are unavailable'));
  else tiles.push(statTile('Indexing now', jobs.length ? plural(jobs.length, 'job', 'jobs') : 'nothing',
    jobs.length ? jobs.map((r) => jobText(r.job, r.name)).join(' · ') : 'no repository of this workspace is being indexed'));
  const hero = el('div', { class: 'code-hero' }, tiles);

  // --- repository cards --------------------------------------------------------------------------
  function repairControl(row, paint) {
    if (!isAdmin) return el('span', { class: 'muted small' }, row.autoRepair ? 'repair is on' : 'repair is off');
    const btn = el('button', { class: 'btn btn-small', type: 'button', title: 'Whether kaarne re-reads this repository\'s changed files by itself' },
      row.autoRepair ? 'Turn repair off' : 'Turn repair on');
    btn.addEventListener('click', async () => {
      btn.disabled = true;
      try {
        await api.patch(`/api/repos/${row.repoId}`, { autoRepair: !row.autoRepair });
        row.autoRepair = !row.autoRepair;
        paint();
      } catch (e) {
        btn.disabled = false;
        replace(row.errorSlot, el('span', { class: 'notice notice-critical small' }, friendlyMessage(e)));
      }
    });
    return btn;
  }

  function profileControl(row, paint) {
    const cp = row.contentProfile;
    if (!isAdmin || !cp) return null;
    const set = async (value) => {
      try {
        const updated = await api.patch(`/api/repos/${row.repoId}`, { contentProfile: value });
        row.contentProfile = updated?.contentProfile ?? null;
        paint();
      } catch (e) {
        replace(row.errorSlot, el('span', { class: 'notice notice-critical small' }, friendlyMessage(e)));
      }
    };
    const other = cp.profile === 'code' ? 'documents' : 'code';
    const kids = [];
    const mark = el('button', { class: 'btn btn-small', type: 'button', title: `Say by hand that this repository holds ${other}` }, `Mark as ${other}`);
    mark.addEventListener('click', () => { mark.disabled = true; set(other); });
    kids.push(mark);
    if (cp.setByHand) {
      const back = el('button', { class: 'btn btn-small', type: 'button', title: 'Go back to what Kaarne guessed' }, 'Use the guess');
      back.addEventListener('click', () => { back.disabled = true; set(null); });
      kids.push(back);
    }
    return kids;
  }

  function reindexHint(row) {
    if (!row.behind) return null;
    if (!row.localRoot) return el('div', { class: 'muted small' }, 'not indexed locally on this machine — no re-index possible from here');
    const instruction = `index(action="directory", repo="${row.repoPath}", extension="<ext>")`;
    return el('div', { class: 'small code-repo-hint' },
      el('span', { class: 'muted' }, 'ask your agent: '), el('span', { class: 'mono' }, instruction), ' ', copyButton(instruction, 'Copy'));
  }

  function repoCard(row) {
    const wrap = el('div', { class: 'code-repo' });
    row.errorSlot = el('div', { class: 'code-repo-error' });
    const paint = () => {
      const chips = row.behind
        ? [
          row.changed ? chip(`${fmtCount(row.changed)} changed`, { tone: 'warning' }) : null,
          row.missing ? chip(`${fmtCount(row.missing)} missing`, { tone: 'critical' }) : null,
          row.edited ? chip(`${fmtCount(row.edited)} edited, not yet indexed`, { tone: 'info' }) : null,
        ].filter(Boolean)
        : [chip('up to date', { tone: 'good' })];
      if (row.job) chips.push(chip(`indexing ${Math.round((row.job.progress ?? 0) * 100)} %`, { tone: 'info' }));
      const badge = contentProfileBadge(row.contentProfile);
      if (badge) chips.push(chip(badge.text, { tone: badge.tone, title: badge.title }));
      const size = row.files != null
        ? `${plural(row.files, 'file', 'files')} · ${plural(row.symbols ?? 0, 'symbol', 'symbols')}`
        : (row.tracked != null ? `${plural(row.tracked, 'file', 'files')} tracked` : null);
      const indexed = row.lastIngestAt ? `indexed ${fmtAgo(row.lastIngestAt)}` : 'never indexed';
      // The state card is the leaf and holds its own hint and actions — no naked rows
      // under it in the transparent panel. The card is rebuilt on every paint, so nothing else writes into it.
      const repoState = stateCard({
        state: row.behind ? 'needs-you' : 'done', title: row.name, meta: row.behind ? 'behind' : 'fresh',
        chips, chipsSig: `${row.changed}/${row.missing}/${row.edited}/${row.job ? 'j' : ''}/${row.contentProfile?.profile ?? ''}/${row.contentProfile?.setByHand ? 'h' : 'g'}`,
        line: size, foot: `${indexed} · ${row.autoRepair ? 'repairs itself' : 'repair is off'}`,
      });
      repoState.append(
        ...[reindexHint(row)].filter(Boolean),
        el('div', { class: 'code-repo-actions' },
          el('a', { class: 'btn btn-small', href: firstLinkFor(row).href }, firstLinkFor(row).text),
          el('a', { class: 'btn btn-small', href: secondLinkFor(row).href }, secondLinkFor(row).text),
          repairControl(row, paint),
          ...(profileControl(row, paint) ?? []),
          row.errorSlot));
      replace(wrap, repoState);
    };
    paint();
    return wrap;
  }

  // --- the folder map ------------------------------------------------------------------------------
  // One collapsible card per repository: a flowing row of blocks, one per top-level folder, wider the more files it
  // holds and darker the heavier it is (the tier is a data attribute, the colour comes from the stylesheet). A block
  // opens the repository in the Explorer: the Explorer opens a file, not a folder, so there is no deeper link.
  const WEIGHT_TIERS = 4;
  function mapBlock(block, row, heaviest, metric) {
    const tier = Math.min(WEIGHT_TIERS, Math.max(1, Math.ceil((block.weight / heaviest) * WEIGHT_TIERS)));
    const what = block.other
      ? (block.folded ? `other (${plural(block.folded, 'smaller folder', 'smaller folders')} and the files at the root)` : 'other (the files at the root)')
      : block.name;
    const size = metric === 'lines' ? `${fmtLines(block.lines)} lines` : plural(block.files, 'file', 'files');
    const a = el('a', {
      class: 'code-map-block' + (block.other ? ' code-map-other' : ''), href: `#/repos/${row.repoId}/browse`, 'data-weight': String(tier),
      title: `${what} · ${plural(block.files, 'file', 'files')}${metric === 'lines' ? ` · ${fmtLines(block.lines)} lines` : ''} · ${Math.round(block.share * 100)} % of ${row.name} — open ${row.name} in the Explorer`,
    },
    el('span', { class: 'code-map-name' }, block.name),
    el('span', { class: 'code-map-files muted small' }, size));
    a.style.flexGrow = String(block.weight);
    a.style.flexBasis = `${Math.max(9, Math.round(block.share * 100))}%`;
    return a;
  }

  // The metric the blocks are weighed by ('files' | 'lines'), shared by every card of the map; the switch is drawn only
  // when some repository reports lines. A card keeps the tree it fetched, so switching never asks the server again.
  let mapMetric = 'files';
  const mapPainters = [];

  function mapCard(row) {
    const body = el('div', { class: 'code-map-body' }, el('div', { class: 'muted small' }, 'Counting the files…'));
    const sizeNote = el('span', { class: 'muted small' }, '· block size = number of files');
    const details = el('details', { class: 'code-map-card', open: '' },
      el('summary', { class: 'code-map-summary' }, el('strong', { class: 'code-map-repo' }, row.name), ' ', sizeNote), body);
    let tree = null;
    const paint = () => {
      if (!tree) return;
      const lineCounts = tree.lineCounts && typeof tree.lineCounts === 'object' ? tree.lineCounts : {};
      const counted = Object.keys(lineCounts).length;
      const metric = mapMetric === 'lines' ? 'lines' : 'files';
      const blocks = folderBlocks(tree.paths, { metric, lineCounts });
      const totalLines = Object.values(lineCounts).reduce((n, v) => n + (Number.isFinite(v) ? v : 0), 0);
      sizeNote.textContent = metric === 'lines'
        ? (blocks.length ? `· ${fmtLines(totalLines)} lines in ${plural(counted, 'counted file', 'counted files')} · block size = lines of code` : '')
        : `· ${plural(tree.paths.length, 'file', 'files')} · block size = number of files`;
      if (!tree.paths.length) { replace(body, el('div', { class: 'muted small' }, 'No file of this repository is indexed yet.')); return; }
      if (!blocks.length) { replace(body, el('div', { class: 'muted small' }, 'No line is counted for this repository yet — its files get their lines counted the next time they are indexed.')); return; }
      const heaviest = Math.max(...blocks.map((b) => b.weight));
      replace(body, el('div', { class: 'code-map-blocks' }, blocks.map((b) => mapBlock(b, row, heaviest, metric))));
    };
    mapPainters.push(paint);
    settled(api.get(`/api/repos/${row.repoId}/tree`)).then(({ value, error }) => {
      if (error || !Array.isArray(value?.paths)) {
        sizeNote.textContent = '';
        replace(body, el('div', { class: 'muted small code-map-failed' }, 'Folder listing is not available.'));
        return;
      }
      tree = value;
      paint();
    });
    return details;
  }

  function metricSwitch() {
    const metrics = ['files', 'lines'];
    const buttons = metrics.map((metric) => {
      const btn = el('button', { class: 'btn btn-small code-map-metric-btn', type: 'button', 'aria-pressed': metric === mapMetric ? 'true' : 'false', title: `Size the blocks by ${metric === 'lines' ? 'lines of code' : 'number of files'}` }, metric === 'lines' ? 'Lines' : 'Files');
      btn.addEventListener('click', () => {
        mapMetric = metric;
        buttons.forEach((b, n) => b.setAttribute('aria-pressed', metrics[n] === mapMetric ? 'true' : 'false'));
        for (const paint of mapPainters) paint();
      });
      return btn;
    });
    return el('div', { class: 'code-map-metric', role: 'group', 'aria-label': 'Block size' }, el('span', { class: 'muted small' }, 'Block size:'), buttons);
  }

  // --- panels ------------------------------------------------------------------------------------
  // A 403 on the freshness read (a viewer or contributor; Maintainers and administrators read it) is said plainly in the
  // panels that draw from it, not drawn as an error. The tiles above keep their "—". Any other failure is the error notice as before.
  const freshnessNotice = (err) => (isRefused(err) ? notice('info', FRESHNESS_MAINTAINERS_TEXT) : errorNotice(err));
  const panels = [
    {
      id: 'repositories', title: 'Repositories', icon: 'folder',
      mount(body) {
        if (fresh.error) replace(body, freshnessNotice(fresh.error));
        else if (!rows.length) replace(body, emptyState({ text: 'No repository is tracked in this workspace yet — register one under Projects.' }));
        else replace(body, el('div', { class: 'code-repos' }, rows.map(repoCard)));
        return undefined;
      },
    },
    {
      id: 'map', title: 'Folder map', icon: 'hub',
      mount(body) {
        if (fresh.error) { replace(body, freshnessNotice(fresh.error)); return undefined; }
        if (!rows.length) { replace(body, emptyState({ text: 'No repository is tracked in this workspace yet — there is nothing to map.' })); return undefined; }
        mapPainters.length = 0; // a re-mount draws new cards: the old cards' painters are gone with them
        replace(body, el('div', { class: 'code-map' },
          hasLines ? metricSwitch() : null,
          rows.map(mapCard),
          el('p', { class: 'muted small code-map-note' },
            'Folder sizes are counted from the file tree. Which folder holds the changed files is not recorded: freshness is known per repository only.')));
        return undefined;
      },
    },
    {
      id: 'languages', title: 'Languages', icon: 'code',
      mount(body) {
        if (stats.error) { replace(body, errorNotice(stats.error)); return undefined; }
        if (!langRows.length) { replace(body, emptyState({ text: 'Nothing is indexed in this workspace yet.' })); return undefined; }
        replace(body, el('div', { class: 'code-langs' }, langRows.map((l) => {
          const fill = el('span', { class: 'code-lang-fill' });
          fill.style.width = `${l.pct}%`;
          return el('div', { class: 'code-lang', title: `${fmtCount(l.files)} files` },
            el('span', { class: 'code-lang-name' }, l.name),
            el('span', { class: 'code-lang-bar', 'aria-hidden': 'true' }, fill),
            el('span', { class: 'code-lang-pct mono' }, `${l.pct} %`));
        })));
        return undefined;
      },
    },
    ...(hasLines ? [{
      id: 'lines', title: 'Lines of code', icon: 'clipboard',
      mount(body) {
        const bars = loc.rows.map((r) => {
          const fill = el('span', { class: 'code-lang-fill' });
          fill.style.width = `${r.pct}%`;
          return el('div', { class: 'code-lang code-loc', title: `${fmtCount(r.lines)} lines` },
            el('span', { class: 'code-lang-name' }, r.name),
            el('span', { class: 'code-lang-bar', 'aria-hidden': 'true' }, fill),
            el('span', { class: 'code-lang-pct mono' }, fmtLines(r.lines)));
        });
        replace(body, el('div', { class: 'code-langs' }, bars,
          loc.uncounted.length
            ? el('p', { class: 'muted small code-loc-note' }, `Not counted yet: ${loc.uncounted.join(', ')} — lines are counted when a file is indexed.`)
            : null,
          el('p', { class: 'muted small code-loc-note' }, 'Lines of text files as indexed; binary files are not counted.')));
        return undefined;
      },
    }] : []),
    {
      id: 'pages', title: 'The three pages', icon: 'dashboard',
      mount(body) {
        const filesTracked = rows.reduce((n, r) => n + (r.files ?? 0), 0);
        const links = ctx.state.status?.rowCounts?.edge_current;
        replace(body, el('div', { class: 'code-pages' },
          card({ variant: 'tile', title: 'Explorer', href: explorerHref(ctx.state), body: [
            el('div', { class: 'stat-value' }, repoFeed.error ? '—' : fmtCount(filesTracked)),
            el('div', { class: 'stat-note' }, 'files in this workspace, with their history →')] }),
          card({ variant: 'tile', title: 'Atlas', href: '#/atlas', body: [
            el('div', { class: 'stat-value' }, links != null ? fmtCount(links) : '—'),
            el('div', { class: 'stat-note' }, 'links in the graph, all workspaces →')] }),
          card({ variant: 'tile', title: 'Freshness', href: '#/freshness', body: [
            el('div', { class: 'stat-value' }, fresh.error ? '—' : fmtCount(filesBehind)),
            el('div', { class: 'stat-note' }, 'files behind →')] })));
        return undefined;
      },
    },
  ];

  const page = panelPage({
    ctx, key: 'code', v2: true,
    header: {
      title: 'Code',
      sub: `Can I trust the index? One card per repository, with its freshness and the repair switch${fresh.error ? '' : ` · ${plural(rows.length, 'repository', 'repositories')}`}`,
    },
    panels,
  });
  page.element.classList.add('code-page');
  if (hasLines) page.element.classList.add('code-has-lines');
  // The tiles sit between the toolbar and the panels (the sticky
  // toolbar's opaque strip is drawn over whatever is directly above it and would cut them).
  page.element.insertBefore(hero, page.host.element);
  // The page for what the "Indexing now" tile only counts.
  page.element.insertBefore(el('p', { class: 'muted small jobs-page-link' }, el('a', { href: '#/jobs' }, 'Jobs: running, waiting and finished, with their warnings →')), page.host.element);

  if (!fresh.error) {
    page.setSummary('repositories', rows.length ? `${rows.length - behindRows.length} fresh · ${behindRows.length} behind` : 'none tracked');
    if (behindRows.length) page.setBadge('repositories', { tone: 'warning', count: behindRows.length });
  }
  if (!stats.error && langRows.length) page.setSummary('languages', 'share of files, all repositories together');
  if (!fresh.error && rows.length) page.setSummary('map', 'one block per top folder, sized by files');
  if (hasLines) page.setSummary('lines', 'per repository, counted when files are indexed');
  page.setSummary('pages', 'each with its one live number');
  return mountPage(container, page);
}
