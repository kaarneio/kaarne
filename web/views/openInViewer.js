// SPDX-License-Identifier: AGPL-3.0-or-later
// The "Open in viewer" action of a file in the Explorer
// (views/browse.js) and the wiki (views/wiki.js).
//
// Both pages read the INDEX (stored text only). The viewer reads the DISK: it draws an HTML file, offers
// Source / Balanced / Interactive, "Open in window", "Open in browser" (desktop). So the action opens the viewer on the
// file's LOCAL path -- the repository's local root plus the path the index stored -- and exists only when this Kaarne
// holds a checkout of the repository (GET /api/content/roots names it). No checkout, or roots that cannot be read:
// no action at all, never a dead one. No new route: the link is ui/viewerLink.js's own <a href="#/view?src=..">, so a
// plain click opens the modal and Ctrl / middle click opens the address in a tab.
import { api as defaultApi } from '../api.js';
import { loadContentRoots } from '../render/fileLinks.js';
import { localRef, repoLocalPath } from '../ui/viewer.js';
import { viewLink } from '../ui/viewerLink.js';

// The file's path on this machine, or null (the repository has no local checkout here, or the roots could not be read).
export async function repoFileLocalPath(repoId, repoPath, { api = defaultApi } = {}) {
  if (repoId == null || !repoPath) return null;
  const roots = await loadContentRoots(api).catch(() => null);
  const root = roots?.repos.find((r) => String(r.repoId) === String(repoId));
  return root ? repoLocalPath(root.localRoot, repoPath) : null;
}

// -> an <a class="btn btn-small open-in-viewer"> or null.
export async function openInViewerAction(repoId, repoPath, { api = defaultApi } = {}) {
  const local = await repoFileLocalPath(repoId, repoPath, { api });
  if (!local) return null;
  return viewLink(localRef(local), 'Open in viewer', {
    className: 'btn btn-small open-in-viewer',
    title: 'Open this file from the checkout on this machine in the viewer (drawn, with its modes)',
  });
}
