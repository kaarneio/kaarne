// SPDX-License-Identifier: AGPL-3.0-or-later
// Image attachments for a message box (paste or browse) — extracted from
// orchestratorComposer.js's mountComposer() (image-paste) so the
// Ask AI rail's idle composer, which has no session to mount
// the real composer against yet, runs the SAME pipeline instead of a copy.
// Behaviour is unchanged from what mountComposer did inline: base64 in the
// POST body, the /messages route's caps (6 images, ~5 MB each), a removable
// thumbnail per image in a `.composer-attachments` strip.

import { el, replace, notice } from '../dom.js';
import { notify } from '../ui/notices.js'; // UX-NOTICES

// Mirror of the /messages route's own caps — enforced there too; checked
// here first so the user hears about an oversized paste immediately, not
// after uploading megabytes just to get a 413 back.
export const MAX_IMAGES = 6;
export const MAX_IMAGE_BYTES = 5 * 1024 * 1024;

// message: the caller's own message slot (warnings land there).
// Returns { strip, fileInput, attachBtn, addImageFile, onPaste, bindDrop, count, images, clear }.
export function createImageAttachments({ message }) {
  // { mediaType, data (base64), name
  // (threaded through to the /messages route's own optional `name`
  // field, purely for display: the transcript's attachment marker and
  // orchestrator(wait)'s messages[].attachments summary), thumb (node) }
  const attachments = [];
  let reading = 0; // files accepted but not yet read: a drop of 7 files must hit the cap on the 7th, not after all 7 have loaded
  const strip = el('div', { class: 'composer-attachments' });

  function addImageFile(file) {
    if (!file || !file.type.startsWith('image/')) return;
    if (file.size > MAX_IMAGE_BYTES) {
      replace(message, notice('warning', `"${file.name || 'image'}" is over the 5 MB per-image limit.`));
      notify(`"${file.name || 'image'}" is over the 5 MB per-image limit.`, { variant: 'warning', id: 'attach' }); // UX-NOTICES
      return;
    }
    if (attachments.length + reading >= MAX_IMAGES) {
      replace(message, notice('warning', `At most ${MAX_IMAGES} images per message.`));
      notify(`At most ${MAX_IMAGES} images per message.`, { variant: 'warning', id: 'attach' }); // UX-NOTICES
      return;
    }
    const reader = new FileReader();
    reading += 1;
    reader.onerror = () => { reading = Math.max(0, reading - 1); };
    reader.onload = () => {
      reading = Math.max(0, reading - 1);
      const dataUrl = String(reader.result);
      const att = { mediaType: file.type, data: dataUrl.slice(dataUrl.indexOf(',') + 1), name: file.name || '' };
      const thumb = el('div', { class: 'composer-thumb' },
        el('img', { src: dataUrl, alt: file.name || 'attached image' }),
        el('button', {
          class: 'composer-thumb-remove', type: 'button', title: 'Remove this image', 'aria-label': `Remove ${file.name || 'this image'}`,
          onclick: () => {
            const at = attachments.indexOf(att);
            attachments.splice(at, 1);
            const next = thumb.nextSibling;
            thumb.remove();
            // UX-NOTICES: removing is undoable for the length of the notice.
            notify(`Removed ${att.name || 'the image'}.`, {
              variant: 'info', id: 'attach',
              undo: () => { attachments.splice(Math.min(at, attachments.length), 0, att); strip.insertBefore(thumb, next && next.parentNode === strip ? next : null); },
            });
          },
        }, '×'));
      att.thumb = thumb;
      attachments.push(att);
      strip.append(thumb);
      notify(`Attached ${att.name || 'an image'} (${attachments.length}/${MAX_IMAGES}).`, { variant: 'info', id: 'attach', duration: 2500 }); // UX-NOTICES
    };
    reader.readAsDataURL(file);
  }

  const fileInput = el('input', { type: 'file', accept: 'image/*', multiple: true, class: 'composer-file-input' });
  fileInput.hidden = true;
  fileInput.addEventListener('change', () => {
    for (const file of fileInput.files) addImageFile(file);
    fileInput.value = ''; // re-selecting the same file must fire change again
  });
  const attachBtn = el('button', {
    class: 'btn btn-small', type: 'button',
    title: 'Attach images (or just paste one into the message box).',
    onclick: () => fileInput.click(),
  }, 'Attach');

  // Pasting an image file lands it in the attachment strip instead of the
  // browser's default (a useless "[image.png]" text placeholder).
  // A plain-text paste is untouched.
  function onPaste(ev) {
    const files = [...(ev.clipboardData?.items ?? [])]
      .filter((item) => item.kind === 'file')
      .map((item) => item.getAsFile())
      .filter((file) => file && file.type.startsWith('image/'));
    if (!files.length) return;
    ev.preventDefault();
    files.forEach(addImageFile);
  }

  // DROP (reused by the ask form): a file dragged onto `target` lands in the strip like a pasted one.
  // `overClass` is on `mark` (default: the target itself) while a file is over the target (the caller styles it; a target that draws no box
  // of its own, such as a display: contents holder, hands in the node that shows the zone). Only a drag that carries files is taken, so a
  // dragged piece of text still drops into a text box as it always did. A dropped file that is not an image is said, not skipped.
  // Returns an unbind function. The composer and the Inbox never call this.
  function bindDrop(target, { overClass = 'qi-over', mark = target } = {}) {
    const hasFiles = (ev) => [...(ev.dataTransfer?.types ?? [])].includes('Files');
    let depth = 0; // dragenter / dragleave fire for every child the pointer crosses
    const setOver = (on) => { mark.classList?.toggle(overClass, on); };
    const onEnter = (ev) => { if (!hasFiles(ev)) return; ev.preventDefault(); depth += 1; setOver(true); };
    const onOver = (ev) => { if (!hasFiles(ev)) return; ev.preventDefault(); if (ev.dataTransfer) ev.dataTransfer.dropEffect = 'copy'; setOver(true); };
    const onLeave = (ev) => { if (!hasFiles(ev)) return; depth = Math.max(0, depth - 1); if (!depth) setOver(false); };
    const onDrop = (ev) => {
      if (!hasFiles(ev)) return;
      ev.preventDefault();
      depth = 0;
      setOver(false);
      const files = [...(ev.dataTransfer?.files ?? [])];
      const others = files.filter((f) => !f.type?.startsWith('image/'));
      files.forEach(addImageFile);
      if (others.length) replace(message, notice('warning', `Only images can be attached: "${others[0].name || 'file'}"${others.length > 1 ? ` and ${others.length - 1} more` : ''} not added.`));
    };
    target.addEventListener('dragenter', onEnter);
    target.addEventListener('dragover', onOver);
    target.addEventListener('dragleave', onLeave);
    target.addEventListener('drop', onDrop);
    return () => {
      target.removeEventListener('dragenter', onEnter);
      target.removeEventListener('dragover', onOver);
      target.removeEventListener('dragleave', onLeave);
      target.removeEventListener('drop', onDrop);
    };
  }

  return {
    strip, fileInput, attachBtn, addImageFile, onPaste, bindDrop,
    count: () => attachments.length,
    // The wire shape of the /messages route's `images` field ([] when none).
    images: () => attachments.map(({ mediaType, data, name }) => ({ mediaType, data, name })),
    clear: () => { attachments.length = 0; replace(strip); },
  };
}
