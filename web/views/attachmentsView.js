// SPDX-License-Identifier: AGPL-3.0-or-later
// Attachments on a received/sent message — the
// READ side of what imageAttachments.js sends. One renderer for the Inbox thread
// bubble, the channel post and the phone page, so all three draw the same strip.
//
// CONTRACT: a thread message from GET
// /api/inbox/:thread/messages and a channel post both carry
//   attachments: [{ n, name, mediaType, bytes, url }]     (absent/empty when none)
// where url is served with the stored mediaType under the same auth as the read.
// An image (mediaType image/*) draws as a thumbnail; a click opens the content viewer
// (ui/viewer.js) over the post's viewable attachments (‹ n / N ›). A pdf / text /
// log / json… attachment opens in the viewer too; anything else is a download link with its
// name and size. The viewer module is loaded on the first click, not at import: the phone
// page imports this file for droppedNote() and must not pull the dashboard's modal kit.
// Everything is theme-token styled (style.css, .message-attachments*), no colours here.

import { el, replace } from '../dom.js';
import { attachmentBlob, attachmentDataUrl } from '../api.js';

export function formatBytes(n) {
  const b = Number(n);
  if (!Number.isFinite(b) || b < 0) return '';
  if (b < 1024) return `${b} B`;
  if (b < 1024 * 1024) return `${(b / 1024).toFixed(b < 10 * 1024 ? 1 : 0)} KB`;
  return `${(b / (1024 * 1024)).toFixed(1)} MB`;
}

export const isImageAttachment = (a) => typeof a?.mediaType === 'string' && a.mediaType.startsWith('image/');

// Only same-origin paths and http(s) URLs are linked: an attachment url never
// becomes a javascript: href, whatever the server sent.
function safeUrl(url) {
  const u = String(url ?? '');
  return u.startsWith('/') || /^https?:\/\//i.test(u) ? u : null;
}

// AUTH: the attachment routes take `Authorization: Bearer` only, and a
// plain <img src=url> / <a href=url> sends no header — so the browser got a 401 and drew a broken
// "image.png" placeholder. The bytes are fetched through api.js (header included) instead: the
// thumbnail shows them as a data: URL (the only inline source the page CSP allows), a click opens
// the full image / saves the file through an object URL. href stays on the link for the context
// menu and for no-JS readers, but the click never navigates to it.
const THUMBS = new Map(); // url -> Promise<data: url>; a re-drawn post does not refetch its pictures
const THUMBS_MAX = 80;
function thumbnailSource(url) {
  let hit = THUMBS.get(url);
  if (!hit) {
    hit = attachmentDataUrl(url);
    hit.catch(() => THUMBS.delete(url)); // a failure is retried by the next draw
    THUMBS.set(url, hit);
    if (THUMBS.size > THUMBS_MAX) THUMBS.delete(THUMBS.keys().next().value);
  }
  return hit;
}

function withObjectUrl(blob, use) {
  const objectUrl = URL.createObjectURL(blob);
  use(objectUrl);
  setTimeout(() => URL.revokeObjectURL(objectUrl), 60_000); // long enough for the tab to load / the save to start
}

function saveOrOpen(link, url, name, mode) {
  attachmentBlob(url).then((blob) => {
    withObjectUrl(blob, (objectUrl) => {
      if (mode === 'open') { window.open(objectUrl, '_blank', 'noopener'); return; }
      const save = document.createElement('a');
      save.href = objectUrl; save.download = name;
      document.body.append(save); save.click(); save.remove();
    });
    link?.classList?.remove('message-attachment-failed');
  }, () => { link?.classList?.add('message-attachment-failed'); link?.setAttribute?.('title', `${name} — could not be loaded`); });
}

// The viewer is opened through ui/viewerLink.js (the one door every entry point shares), loaded on the first click.
// `opener(rows, row)` -> Promise<boolean>: true = the viewer is showing `row` with its viewable siblings as the set,
// false = the viewer cannot show this one. A test passes its own.
const viewerOpener = (rows, row) => import('../ui/viewerLink.js').then((m) => m.openAttachments(rows, row));

// A click: the viewer when it can show the attachment, else what this strip always did (an image in a new tab, a file saved).
function openOrSave(url, name, mode, rows, row, opener) {
  return (ev) => {
    ev.preventDefault();
    const link = ev.currentTarget;
    const fallback = () => saveOrOpen(link, url, name, mode);
    Promise.resolve().then(() => opener(rows, row)).then((opened) => { if (!opened) fallback(); }, fallback);
  };
}

// `rows` = the attachments of the same message / post (the viewer's set), `opener` = a test's stand-in for the viewer.
export function attachmentNode(a, rows = [a], opener = viewerOpener) {
  const url = safeUrl(a?.url);
  const name = a?.name || `attachment ${a?.n ?? ''}`.trim();
  const size = formatBytes(a?.bytes);
  if (!url) {
    // No fetchable url (e.g. dropped by the server): say so rather than draw a dead link.
    return el('span', { class: 'message-attachment message-attachment-file muted small' }, size ? `${name} (${size})` : name);
  }
  if (isImageAttachment(a)) {
    const img = el('img', { alt: name });
    const link = el('a', {
      class: 'message-attachment message-attachment-image', href: url, target: '_blank', rel: 'noopener',
      title: size ? `${name} · ${size} — open full size` : `${name} — open full size`,
      onclick: openOrSave(url, name, 'open', rows, a, opener),
    }, img);
    thumbnailSource(url).then((src) => { img.setAttribute('src', src); }, () => {
      // Not loadable (401/404/offline): a labelled note beats a broken-image icon.
      link.classList.add('message-attachment-failed');
      link.setAttribute('title', `${name} — could not be loaded`);
      replace(link, `${name} (image could not be loaded)`);
    });
    return link;
  }
  return el('a', {
    class: 'message-attachment message-attachment-file', href: url, target: '_blank', rel: 'noopener',
    download: name, title: `Download ${name}`, onclick: openOrSave(url, name, 'save', rows, a, opener),
  }, size ? `${name} · ${size}` : name);
}

// An image-only thread reply is stored with a stand-in line because Inbox rows need
// non-empty text: "[image: a.png]" / "[images: a.png, b.png]" (the server's words). When the row
// also carries attachments[] the thumbnails say it better, so the line is hidden. A real text
// that merely looks like it is only hidden when attachments exist too.
const IMAGE_PLACEHOLDER_RE = /^\[images?: [^\]\n]*\]$/;
export function isImagePlaceholderText(text, attachments) {
  return Array.isArray(attachments) && attachments.length > 0
    && typeof text === 'string' && IMAGE_PLACEHOLDER_RE.test(text.trim());
}

// null when there is nothing to draw, so a caller can pass it straight into el().
export function attachmentsNode(attachments, { opener = viewerOpener } = {}) {
  const list = Array.isArray(attachments) ? attachments.filter(Boolean) : [];
  if (!list.length) return null;
  return el('div', { class: 'message-attachments' }, list.map((a) => attachmentNode(a, list, opener)));
}

// The server drops an over-cap / malformed entry and says so: droppedAttachments
// [{name, mediaType, reason}] on the post response. null when nothing was dropped.
export function droppedNote(res) {
  const list = Array.isArray(res?.droppedAttachments) ? res.droppedAttachments : [];
  if (!list.length) return null;
  return `Not delivered: ${list.map((d) => (typeof d === 'string' ? d : `${d?.name || 'attachment'}${d?.reason ? ` (${d.reason})` : ''}`)).join(', ')}`;
}
