<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->
# kaarne brand assets

The approved set is the mock-up set **as it is** - mark B (raven head tile) and the `kaarne` wordmark, light and dark. No redraw. Source of truth: the SVG files in this folder. Every raster in the repository is derived from them.

*kaarne* is an old Finnish word for the raven. The wordmark is always lowercase `kaarne`; in running text the name is "Kaarne". The trademark is filed as a word mark only; the raven mark is not a registered mark.

The raven mark and the wordmark were generated in kaarne agent sessions. They are temporary and may be replaced.

## Files

| File | What |
|---|---|
| `kaarne-mark.svg` / `kaarne-mark-dark.svg` | Mark B, 64x64 viewBox: rounded tile (r 14) with the raven's head cut out. Light-ground and dark-ground tokens. |
| `kaarne-wordmark.svg` / `kaarne-wordmark-dark.svg` | Mark B locked up with the word `kaarne`, 268x64 viewBox. Ink on light, white on dark. |
| `../../favicon.svg` | The browser-tab icon: the mark, switching light/dark by `prefers-color-scheme` inside the SVG. Linked from `web/index.html` and `web/m.html` (`<link rel="icon" href="./favicon.svg">`). |
| `../../../desktop/src-tauri/icons/*` | Generated rasters for the desktop shell (see below). `tauri.conf.json` references `icons/icon.ico`. |

The wordmark text is **live `<text>`** (font-family `system-ui, 'Segoe UI', sans-serif`, 46 px, weight 750, letter-spacing -0.5), exactly as in the mock-up, so its letterforms depend on the viewer's system font. Outlining it in a chosen typeface is a later brand-polish step; the SVG stays the source when that happens. Raster renders of the wordmark are therefore machine-dependent; the mark is not (pure paths).

## Colour tokens

No colour is invented: every hex below is a `web/style.css` token. `node tools/brand/render.mjs --check` fails if an SVG uses a hex that is not the token value.

| Role in the SVG | Light | Token (light `:root`) | Dark | Token (dark `prefers-color-scheme` / `[data-theme=dark]`) |
|---|---|---|---|---|
| Tile and eye | `#a1652c` | `--accent` | `#b17540` | `--accent` |
| Raven head | `#f9f9f7` | `--page` | `#0d0d0d` | `--page` |
| Wordmark ink | `#0b0b0b` | `--text-primary` | `#ffffff` | `--text-primary` |

Use the light files on light grounds and the dark files on dark grounds; do not recolour.

## Usage

- **Clear space:** keep at least one quarter of the tile's width (16 units of 64) free on every side of the mark; in the lock-up, the gap between tile and word (14 units at this scale) is the minimum between them.
- **Minimum size:** the mark 16 px (browser tab / ICO 16 entry; the eye is a 2.8-unit dot that merges at this size, the silhouette still reads); the wordmark lock-up 96 px wide. Below that use the mark alone.
- Do not stretch, rotate, outline, add shadows, or set the word in another case.

## Regenerating the rasters

Everything under `desktop/src-tauri/icons/` is produced from `kaarne-mark.svg` by `tools/brand/render.mjs` (Node 22+, no npm packages; it drives a local headless Microsoft Edge to rasterise with a transparent background, set `KAARNE_BROWSER` to another Chromium if Edge is elsewhere, and packs the ICO itself):

```
node tools/brand/render.mjs                  # regenerate icons/ (icon.ico 16/24/32/48/64/128/256, icon.png 512, 32x32, 128x128, 128x128@2x, Square*Logo, StoreLogo)
node tools/brand/render.mjs --check          # verify the SVG colours against web/style.css and that every committed PNG / icon.ico entry has the pixel size it declares
node tools/brand/render.mjs --proof <dir>    # also write 16/32/256 px light+dark proof sheets and a sizes manifest into <dir>
```

The Tauri CLI (`cargo tauri icon`) is not required; the set is the Windows subset it emits. `icon.icns` and the iOS/Android sets are not generated (Windows is the only supported platform today); the script is the place to add them.
