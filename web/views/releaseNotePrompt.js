// SPDX-License-Identifier: AGPL-3.0-or-later
// The "Ask AI" prompt for the
// release-note card on the release page. The builder now lives with the other Ask AI templates in
// askAiTemplates.js; this file keeps the same names so goalDetail.js and its
// unit test are unchanged. PURE: no DOM, no fetch; the human presses Send, nothing here sends or saves anything.
import { releaseNotePrompt, DEFAULT_MAX_CHANGES } from './askAiTemplates.js';

export { DEFAULT_MAX_CHANGES };
export const buildReleaseNotePrompt = releaseNotePrompt;
