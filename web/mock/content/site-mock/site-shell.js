// SPDX-License-Identifier: AGPL-3.0-or-later
// The page's sibling script. Balanced never serves a script, and the frame's sandbox runs none.
document.documentElement.style.background = 'rgb(255, 0, 0)';
try { window.parent.postMessage('site-mock-shell-ran', '*'); } catch (e) { /* none */ }
