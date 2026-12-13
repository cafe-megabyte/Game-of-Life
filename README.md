# Game of Life

An offline Progressive Web App for Conway's Game of Life and other Life-like
rules: Hashlife in C/WebAssembly (SIMD, threads, work stealing), a raster
engine for torus and bounded grids, WebGPU rendering (WebGL2 fallback), files,
editing, soups, PNG and MP4 export, share links, a catalog of 5,112 patterns
with a lexicon from the LifeWiki, megacells (the pattern runs as p1 megacells
in Life), light and dark themes, and an English and German interface. The design is in `Plan.md`; developer notes,
deviations from the plan and the open checks are in `docs/NOTES.md`.

## Build

Only Apple's Command Line Tools are needed; the build never downloads
anything (the XCC linker source is vendored, see `vendor/SOURCE_ARCHIVES.md`).

| Command | What it does |
|---|---|
| `make` | Packs the pattern catalog and lexicon, builds both WASM engines (SIMD, SIMD + threads), runs the WASM smoke test and writes the site to `build/web/` |
| `make check` | Native core checks (Hashlife and raster against naive references, formats, editing, GC, threads), WASM checks for both engines, history, i18n and MP4 muxer checks |
| `make bench` | Native scaling over 1…6 workers and single-threaded WASM throughput |
| `make serve` | Local server with cross-origin isolation: `http://localhost:8080/web/` (app) and `/spike/` (thread and header test) |
| `make inspect` | Counts SIMD and atomic instructions in the compiled engines |
| `make clean` | Removes `build/` |

## Deploy (IONOS or any Apache host)

1. `make`
2. Upload the **contents** of `build/web/` (including the hidden `.htaccess`)
   to the web root over SFTP. Keep the `releases/` folder: open clients may
   still use an older release until they swap. `catalog/` holds the pattern
   catalog (about 6 MB), which the app downloads after it is offline-ready.
3. Upload `build/spike/` (with its `.htaccess`) as `/spike/` once and open it:
   every row must read PASS. "isolation headers present" checks that
   `mod_headers` and `.htaccess` work on the host. Without them the app still
   runs, single-threaded (the service worker adds the headers after the first
   load as a fallback).

## Use

- **Run:** Space starts and stops, `+`/`-` change the speed (shown in
  generations per second: 1/s to 30/s, then 1, 2, 4, … 2^60 generations per
  frame at about 60 frames a second; the slider shows the value in a bubble
  while it is held), `N` steps, `B` steps back within the current run. Undo (`⌘Z`) undoes edits and whole runs.
- **Tools:** Move (`1`), Draw (`2`), Select (`3`), Line (`4`), Rectangle
  (`5`); `F` fits the pattern, `G` goes to a generation. Two fingers always
  pan and zoom on touch screens; a long press opens the context menu.
- **Commands:** the palette (`⌘K`) lists every command with its shortcut.
- **Shape of the universe:** infinite plane (Hashlife), torus or bounded
  plane up to 4096 × 4096 cells. The grid is part of the rule in Golly's
  notation, e.g. `B3/S23:T100,60`, so files and share links keep it.
- **Catalog:** `P` opens the pattern catalog: search, filter by type and
  period, "Open" replaces the universe, "Insert" (or dragging a row onto the
  field) places the pattern as a stamp. Each pattern shows its author and
  source; linked LifeWiki articles appear as lexicon text.
- **Megacells:** `M` turns the pattern into Adam P. Goucher's p1 megacells:
  each cell becomes a 32768 × 32768 Life machine programmed for the current
  rule, one meta generation takes 2^24 generations. The picture stays (the
  view rescales by 2^15) and the speed rises by 2^24, so the megacells react
  as fast as the cells did; zoom in to see the circuitry. `M` again turns the
  meta pattern back into cells and the speed back down. While megacells run,
  editing and the rule are locked. "Dissolve megacells into cells" in the menu
  keeps the machines as plain, editable cells under B3/S23; nothing extends
  the block of megacells from then on.
- **Files:** RLE, Macrocell, Life 1.05/1.06, plaintext; PNG exports embed the
  pattern and can be opened again. Installed as an app, the PWA registers as
  a handler for these file types.

## Project layout

```
core/            C engine: Hashlife, scheduler, GC, rules, formats, editing, raster
web/             PWA: shell, service worker, workers, UI modules, i18n (EN + DE)
web/native/      WASM adapter (the exported functions)
tests/           make check / make bench
build-support/   build scripts, host tools (server, icons, package check), .htaccess;
                 tools/app-icon.swift draws assets/icon.png
vendor/          vendored third-party sources and the license gate table
docs/            research and developer notes
```

## License

MIT (`LICENSE`). Third-party sources keep their own licenses
(`vendor/SOURCE_ARCHIVES.md`): the lexicon texts are GFDL 1.2 or later (from
the LifeWiki); for the conwaylife.com pattern archive and the p1 megacell no
license is stated, and the app names the copyright holder of each pattern.
