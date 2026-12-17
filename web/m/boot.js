// SPDX-License-Identifier: AGPL-3.0-or-later
// web/m/boot.js — the entry point m.html loads. Kept apart from app.js so that
// importing app.js (the tests do) never starts anything.
//
// Static imports only here. plans.js and ask.js load their heavy modules with import()
// on first use; import() is Gecko 67+, below the Gecko 74 api.js already needs.

import { installCompat } from './compat.js';
import { start } from './app.js';

installCompat(); // before the first request: api.js calls AbortSignal.timeout() per call

start().catch(() => {
  const root = document.getElementById('app');
  if (root) root.textContent = 'Kaarne could not start on this browser. Reload the page, or open the desktop dashboard.';
});
