// SPDX-License-Identifier: AGPL-3.0-or-later
// web/ui/endpointLabel.js — the ONE place an endpoint id becomes words. Endpoint labels are
// unique per instance, so a label names exactly one endpoint; a raw endpoint_id (a random
// hash) is never shown.
//
//   endpointLabel(id, endpoints, serverLabel?)
//     id            the endpoint_id a row carries ('', null, undefined = none)
//     endpoints     the GET /api/endpoints list [{endpointId, label}] the view already holds
//     serverLabel   the `endpointLabel` the roster / session JSON carries beside the id —
//                   used when the list does not have the row (a non-admin viewer, a stale list)
//
//   no id                       -> "Ambient default"
//   id found in the list        -> its label
//   id the server labelled      -> that label (never an "unknown endpoint ..." echo of its own)
//   id with no row anywhere     -> "unknown endpoint <first 8 of the id>"

export const AMBIENT_ENDPOINT_LABEL = 'Ambient default';

export const unknownEndpointLabel = (id) => `unknown endpoint ${String(id ?? '').slice(0, 8)}`;

export function endpointLabel(id, endpoints = [], serverLabel = '') {
  const key = String(id ?? '').trim();
  if (!key) return AMBIENT_ENDPOINT_LABEL;
  const list = Array.isArray(endpoints) ? endpoints : [];
  const found = list.find((e) => String(e?.endpointId ?? '') === key);
  if (found && String(found.label ?? '').trim()) return String(found.label);
  const named = String(serverLabel ?? '').trim();
  if (named && named !== AMBIENT_ENDPOINT_LABEL) return named;
  return unknownEndpointLabel(key);
}
