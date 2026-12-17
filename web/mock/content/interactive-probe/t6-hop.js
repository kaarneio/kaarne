// SPDX-License-Identifier: AGPL-3.0-or-later
// The page an Interactive frame moves itself to -- on the dashboard's own origin, served with NO sandbox
// header. Only the frame's sandbox="allow-scripts" attribute keeps it out of the dashboard's origin: it reports what it can read.
(() => {
  const t = (f) => { try { const v = f(); return v === null ? 'null' : String(v); } catch (e) { return `THROW ${e.name}`; } };
  document.documentElement.style.background = 'rgb(120, 40, 140)';
  const out = {
    origin: t(() => self.origin),
    session: t(() => sessionStorage.getItem('kaarne.token')),
    local: t(() => localStorage.getItem('kaarne.token')),
    parentSession: t(() => parent.sessionStorage.getItem('kaarne.token')),
  };
  document.getElementById('hop-out').textContent = JSON.stringify(out, null, 1);
  try { parent.postMessage({ t6probe: 'hop', out }, '*'); } catch (e) { /* none */ }
})();
