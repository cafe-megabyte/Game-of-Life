# Developer notes

Status, design details that are not obvious from the code, deviations from
`Plan.md`, and what is still open. As of 9 December 2026.

## Status by milestone

| Milestone | Status |
|---|---|
| 0 Foundation and spike | Done locally: toolchain, `wasm-threads`, COOP/COEP in the service worker, `server.m` and `.htaccess`. The spike passes in Chromium on macOS. **Open:** Safari (macOS, iOS), Firefox, Chrome on Android, iOS memory maximum, IONOS header test (see "Open checks"). |
| 1 Hashlife core | Done: SIMD kernel, rule parser, formats, native reference tests. |
| 2 Parallelism | Done: Chase–Lev work stealing, lock-free hash table, GC with safe points; `make bench`. |
| 3 Renderer, controls, PWA | Done: WebGPU and WebGL2 renderer, navigation, tools, history and undo, light and dark, EN + DE, auto-update with idle-only hot swap. |
| 4 Raster engine | **Partial:** CPU raster for torus and bounded grids (`core/raster.c`). Not built: the GPU raster, automatic engine selection with hysteresis, cell age and trails. |
| 5 Megacells | Done: geometry from the RLE (locked down by native and WASM checks), programming for every supported rule on the infinite plane, megafying with hash-consed tiles, meta display with cross-fade (switched off for now), instant switch with the speed scaled by 2^24, undo, autosave and hot swap. See "Megacells (plan 7)". |
| 6 Files, catalog, lexicon | Done: files (including PNG import and `launchQueue` handles across the isolation reload), catalog with rule filter through the native core, lexicon from LifeWiki (GFDL), background download for offline use, license page. |
| 7 Editing, analysis, export | Done: editing, soups, analysis, PNG and MP4 export, share URL, palette, context menu, mobile UI. |
| 8 Hardening | Docs and benchmarks done. Offline and update tests ran in Chromium only; IONOS deployment pending. |

## Design notes

- **App icon** (`assets/icon.png`, drawn by `build-support/tools/app-icon.swift`,
  replacing a supplied bitmap): a glider in a 3×3 field on a transparent
  canvas, so the home screen's light or dark background shows through. Live
  cells use mid-tone colours (teal, blue, violet) and empty cells a
  translucent neutral grey; both read on white, black and grey. The build
  derives favicons, Apple Touch and PWA icons from it (maskable ones on black).
- **Memory layout** (`core/arena.c`): one static partition, no allocator.
  Engine block, worker stacks, frames, transfer buffer, two view buffers,
  raster buffers, scratch, hash table, kind and mark bitmaps, node arena.
- **Scratch halves:** the first half belongs to the loader and builder (a hash
  map of 16×16 leaves, then a Morton-sorted bottom-up build); the second half
  belongs to the row reader and writer (`for_each_row` bands, Macrocell
  de-duplication). Saving can therefore run while an edit builds a tree.
- **Addresses:** WASM addresses are formed from integer offsets (`mem_at`),
  never as "null pointer + offset". The latter is undefined behaviour, and at
  `-O3` clang compiled the loader into an endless loop.
- **No function pointers in the core:** the XCC linker cannot relocate
  clang's indirect-call tables. Run sinks dispatch through a `switch`
  (`RUN_*` in `engine.h`), and GC marking calls `gc_mark` directly.
- **GC safe points:** `gc_lock` guards the request, the parking count and the
  epoch; the last worker to park runs the collection. Roots: empty nodes, the
  universe, held handles, live frames, running extractions, and the results of
  finished but not yet completed step jobs.
- **Result cache:** each node caches one result, tagged with the rule epoch
  and the step (0xff for the maximal step 2^(level−2), else k). Changing the
  step size needs no flush, and switching back finds older results still
  cached. The epoch wraps after 2^24 rule changes and then clears all tags.
- **Macrocell origin:** a loaded Macrocell root is centred on the origin,
  like every universe root; 8×8 and 16×16 roots are centred too.
- **Editing:** edits pause the simulation first and form one undo step each.
  Cells that move (paste at an offset, rotate, mirror, fill) go through the
  builder with an offset, then combine with the universe (OR, XOR, AND-NOT).
  Rotating keeps the selection's centre: the new rectangle is shifted by
  `(w − h) / 2`, truncated toward zero, so that rotating four times is exact.
- **Soups:** the seed text is hashed with 64-bit FNV-1a (in JS); the core
  expands it with SplitMix64 into xoshiro256**. With a symmetry, only the
  first cell of each orbit in raster order draws a random value. C4 and D8
  reduce the rectangle to a square. Not compatible with apgsearch (plan 9.4).
- **History:** every held state also remembers its rule, so undoing a rule
  change restores the rule (and with it a torus or bounded grid).
- **Raster engine:** the grid comes from the rule's Golly suffix (`:T` torus,
  `:P` bounded plane, up to 4096 × 4096, top-left cell at
  (−⌊W/2⌋, −⌊H/2⌋) as in Golly). Tiles are leaf-aligned 16×16 blocks.
  Interior tiles skip work when their neighbourhood did not change; edge tiles
  build their window cell by cell, wrapped or cleared. The quadtree remains
  the source of truth: each step converts the raster back into a universe
  root, and the raster reloads whenever the universe or the rule changed. Its
  step size adapts to the measured frame time.
- **Share links:** the pattern is in the URL fragment (deflate-raw +
  base64url, at most 2 KB) with rule, generation and view. The fragment is
  removed after import, so a reload continues from the autosave; pasting a
  link into an open tab works too.
- **Video export:** the current view, frame by frame, from the same sample
  extraction the renderer uses, encoded as H.264 with WebCodecs and muxed by
  `web/mp4-export.js` (no library). At most 1920 × 1080; cells only, no grid
  lines or grid outline.

## Deviations from the plan

- The raster engine runs on the coordinator only, not on the work-stealing
  pool, and only on the CPU. It converts to a quadtree root after every step
  instead of only at keyframes. There is no automatic choice between Hashlife
  and the raster: the unbounded plane always uses Hashlife, bounded grids
  always use the raster.
- `make check` compares the raster with a naive reference, not with a GPU
  raster (there is none yet).
- Cell age and trails (plan 6.3, 9.6) are not built.
- **Megacells, no rotation:** the plan expected the megacells to stand
  rotated by 45°. The spike showed that the lattice is axis-aligned (the
  diamond drawing sits inside its square tile, and the neighbour labels of the
  LifeWiki picture only need turning to match it). The meta pattern therefore
  keeps its orientation, and switching only rescales the view.
- **Megacells, rebuilt at every megatick:** instead of growing the margin only
  when needed, the coordinator reads the meta states at every boundary and
  builds the universe afresh from the template, as a block with a margin of
  at least 2. The block first followed the bounding box exactly, so around a
  blinker it flipped between 5 × 7 and 7 × 5 megacells at every megatick,
  which looked confusing. Now a side moves out at once but moves in only when
  more than 16 megacells beyond the margin are unused (`web/mega-region.js`):
  it stands still around oscillators (measured over 1,803 small oscillators of
  the archive: no side of the bounding box moves by more than 10 cells) and
  follows a spaceship with a bounded trail. A boundary state is a function of
  the meta pattern and the block before it, so held states, autosave and hot
  swap keep the block, and history and rewind stay consistent; a rebuild costs about 1 ms per tick and was even faster
  natively than letting the circuitry run on (the hash-consed tiles repeat).
  The rebuild applies the display deltas (see "Megacells (plan 7)"), so it
  is the evolved boundary state outside the lookup table's eater boxes, and
  there is no jump at the boundary any more.
- **Meta display range:** the cross-fade runs from 512 to 64 device pixels
  per megacell instead of starting at 1 px, so the activation ends with the
  picture of the pattern as it was (the plan's other requirement). It began
  at 1024 px; the user wanted the big cells to give way a little earlier when
  zooming in. **For now it is switched off** (`META_OVERLAY` in
  `coordinator-worker.js`): the user wants to judge the zoom without it.
- **No zoom animation** (the user's choice, after trying both directions):
  switching megacells on or off keeps the picture (the view rescales by 2^15
  at once) and shifts the speed index by 24, so the megacells react as fast
  as the cells did (1/s becomes about 16 Mio./s) and back. The speed no
  longer follows the zoom. With megacells the speed is capped at 2^30 per
  frame (64 megaticks), as every megatick is a rebuild.
- **Clear resets the view:** the universe's origin at the centre, no
  rotation, a zoom that shows the grid lines (8 px per cell, 12 px without a
  Retina display); also when the universe was empty already.
- **Megacells lock edits** (drawing, paste, cut, fill, transform) and the
  rule: they would break the circuitry. Load, soup and clear replace the
  universe and leave megacell mode. Megacells need the infinite plane.
- **Catalog files** are `index.bin`, `lexicon.bin` and `pack-N.bin` (gzip
  JSON) instead of `index.json` plus packs: the `.bin` extension keeps web
  servers from adding `Content-Encoding: gzip` to data that the app unpacks
  itself with `DecompressionStream`.
- **Thumbnails** are drawn from the cached packs when a list row becomes
  visible; they are not stored in OPFS. Unpacking a pack takes milliseconds.
- **Lexicon scope:** the LifeWiki articles that catalog patterns link to
  (`#C …/wiki/<page>`), plus the pages those articles link to that were in the
  export. Links to pages outside the lexicon become plain text.
- **Drag and drop** from the catalog uses the existing text drop: the row
  carries the RLE as `text/plain` and the field pastes it as a stamp. On touch
  devices, "Insert" starts the same stamp.
- The release folder keeps the current release and the two previous ones,
  not all of them.

## Catalog and lexicon (plan 8)

- `build-support/tools/catalog-pack.m` reads `vendor/patterns/conwaylife-all.zip`
  and the LifeWiki export in `vendor/lifewiki/`. It loads every pattern with
  the engine core, built natively (`build-support/tools/catalog-core.c`), so
  the catalog holds exactly the files the core accepts; extending the core
  extends the catalog. The report of dropped files is
  `build/internal/logs/catalog-report.txt`.
- Metadata: name (`#N`), author (`#O`, shown as "Copyright by …"), first
  comment, size, rule, population from the file; type, period, speed,
  discoverer and year from the infobox of the linked LifeWiki article.
- Output: `build/web/catalog/<id>/` (immutable, id = hash of the contents) and
  `build/web/catalog/catalog.json` (the pointer, `no-cache`).
- The app starts the download 3 s after it runs (it is offline-ready by then)
  into its own Cache Storage entry `gol-catalog-<id>`, which the service
  worker never deletes; older catalogs are dropped once a new one is
  complete. Opening the panel before that reads single files from the
  network.
- Size budget, measured on 9 December 2026: 5,112 patterns (18 dropped: 8
  LifeHistory, 10 unsupported bounded grids), 1,746 lexicon pages; 6.0 MB
  compressed (index 0.16 MB, lexicon 0.5 MB, 20 packs).
- A hot swap keeps the document; the new release now loads its own
  `style.css` before it renders (until now the old stylesheet stayed).

## Megacells (plan 7)

- **Template:** `p1megacell.rle` from the vendored archive ships in each
  release as `megacell.rle` (702 KB, cached offline); the coordinator loads it
  on first use. `core/mega.c` checks its landmarks (the Life programming of
  all 512 lookup slots, no boats) and refuses anything else.
- **Geometry** (derived in the spike, documented in `core/mega.c`): cells in
  [0, 32769]², tiles every 32768 cells in x and y, so megacell (i, j) stands
  for cell (i, j). Period 2^24. Lookup slot k is an eater at
  (8230 + 12k, 21943 + 12k), intact (ON) with the cell (x, y + 3). Boat slot s
  at (16931 + 344s, 30116 − 344s); s = 8 is the own state, s = 0…7 the
  neighbours SE, E, NE, N, NW, W, SW, S. Found by matching the 140 intact
  eaters on one diagonal against B3/S23 and by single-neighbour experiments.
- **Megafying:** a tile (level-15 node) is the programmed template piece plus
  the boats of its 3×3 neighbourhood, OR'ed with the two-cell overhang of its
  west, north and north-west neighbours: at most 2^13 variants, built once per
  call. Interior all-OFF areas share one node per level.
- **State display (diamonds):** an ON megacell shows a filled diamond
  (about 261,000 cells of still lifes). The circuitry redraws the fill for the
  next state between about 557,000 and 754,000 generations into each
  megatick; the template has no fill, and about 5,000 of its cells differ
  from an evolved boundary state anyway. Before this, every rebuild started
  with empty diamonds and the meta display stayed on the current state while
  the diamonds showed the next one: the cross-fade blended two different
  generations (seen with a blinker). Now `build-support/tools/megacell-display.c`
  runs one megatick of a soup at build time and derives, per own state, the
  XOR of an evolved boundary tile with its rebuild; the deltas agree for all
  tiles and megaticks, and only the cells in the lookup table's eater boxes
  depend on the rule, so those are left out. They ship as
  `megacell-display.rle` (1.1 MB). `mega_build` applies them, so a rebuild is
  the evolved boundary state (checked natively under HighLife: no tile
  differs outside the eater boxes). The meta display switches to the next
  state at 786,432 generations into a megatick, read from a probe block of
  the fill (`mega_read_root(0, 1)`), which outside the redraw always shows
  the displayed state.
- **Generation:** the megafied generation is the meta generation × 2^24; the
  HUD shows the meta generation and population and, in a line of its own,
  the megafied universe. Steps are powers of two that stop at every boundary.
- **Reading back:** a quadtree walk down to the tiles, memoized by node, that
  checks the five cells of boat 8; it yields the meta pattern as a Hashlife
  root, which the renderer extracts like any root (a sample of 2^z cells is
  2^(z−15) megacells, so the coordinates match).
- **Speed:** switching shifts the speed index by ±24 (see the deviation
  above); the slider then sets the speed directly, up to 2^30 per frame.
  Next to the slider and in its bubble a second line, in a colour of its
  own, gives the meta generations per second ("30 Megagen./s"), or below one
  per second the time one takes ("1 Megagen. pro 4,7 min").
  (A first version coupled the speed to the zoom and animated the switch.)
- **History:** each held state also keeps the meta pattern of its megatick,
  so undo and redo into megacells show the meta pattern at once.
- **Autosave and hot swap** store the meta pattern of the current megatick,
  the meta rule and the block of megacells; the restore megafies it again
  (history starts fresh).
- **Dissolving** ends megacell mode but keeps the universe, at any point of a
  megatick: the same cells under B3/S23, editable, at the same generation. No
  rebuild follows, so the block no longer grows. Checked natively without
  rebuilds: a meta blinker stays right over 8 megaticks; a meta glider meets
  the edge of its 7 × 7 block after 8 and ends as a block. The coordinator
  counts how often the cells were megafied (`scale`; held states, autosave and
  hot swap keep it); the app's view and speed follow this count, so they stay
  on dissolving and are right in any undo order. Megafying dissolved
  megacells again works in principle: building the second level of a blinker
  (7.8 million live cells) took 7.7 s natively and also worked in the
  Chromium pane; running it is not tested.
- **Measured:** natively (one thread) the Gosper glider gun as megacells runs
  at about 0.38 s per megatick, a chaotic 24 × 24 soup (114 cells) at about
  2.2 s; in the Chromium pane (4 threads) a meta LWSS
  ran at about 22 megaticks/s, the meta glider gun at about 2.6 megaticks/s
  after warming up.

## Benchmarks (this Mac, this build)

Native (`make bench`), 256×256 soup, 8192 generations: 1 worker 19 ms,
6 workers 12–14 ms, 6 workers with a small arena 13 ms (8 GCs).

WASM, SIMD module, one thread (jsc):

| Case | Generations/s |
|---|---|
| Hashlife, 256×256 soup, steps of 2^0 | about 22,000 |
| Hashlife, 256×256 soup, steps of 2^10 | about 35,000,000 |
| Raster torus 512×512, steps of 2^8 | about 24,000 |

In Chromium (4 threads, WebGPU): a 948-cell soup runs at about 57 million
generations/s at 2^20 per frame; a 100×60 torus reaches about 106,000
generations/s.

## Verified so far

In the Chromium-based browser pane on macOS, served by the local server:

- spike: every row PASS (isolation, shared memory up to 2 GiB growable,
  atomics, wait/notify, SIMD);
- app: start, run, hyperspeed, step back, undo of a run, drawing, selection,
  rotation, palette, themes, WebGPU and WebGL2 (`?webgl`), HUD;
- megacell display: blinker diamonds and meta cells agree while running
  (Chromium); the app starts with the shipped deltas in Simulator Safari;
- play/pause: the button's icon is only replaced when the state changes
  and icons ignore the pointer, so a click is no longer lost when a state
  update replaced the icon between press and release (frequent under load,
  e.g. with megacells); the button asks for what it shows (play or pause)
  instead of toggling, so a second press while the engine is busy cannot undo
  the first;
- speed slider: takes the toolbar's free width (desktop toolbar up to
  1080 px; on phones a row of its own in portrait, one row in landscape),
  speed always in generations/s, bubble above the thumb while held (below
  it when the toolbar is at the top); the slider follows the pointer itself
  because iOS Safari did not move a styled range input on touch (Simulator,
  iPhone portrait and landscape);
- hot swap: applied while idle and the pattern kept; while running only
  "Update ready", applied on click with generation and pattern kept;
- share link at start and pasted into an open tab; PNG export and re-import;
  MP4 export (the browser decodes the file; frames match the view);
- torus and bounded grids, including undo of the shape change;
- mobile layout in a 375 × 812 emulated viewport.

In Safari on the iOS Simulator (iPhone, served at `http://127.0.0.1:8090`;
`localhost` hangs there):

- start with 2 threads and WebGL2, hot swap with the "updated" notice;
- menu checkmarks, the "Clear universe" confirmation, dialogs above the
  keyboard (the backdrop follows `visualViewport`, only the dialog content
  scrolls, the buttons stay visible);
- opening `.rle` and `.cells` from Files. iOS greys out file types it does
  not know when `<input accept>` lists extensions, so touch devices get no
  `accept` filter and the app rejects unsupported files itself.
- after many reloads in one tab process, WebKit refused the threaded start
  with "Out of memory" until Safari was restarted (plain allocations in a
  test page still worked). The coordinator now falls back to the
  single-threaded engine when the threaded boot fails (tested by forcing the
  failure). When even the single-threaded engine gets no
  memory, the start page now says so ("not enough memory, restart the
  browser") instead of "engine error 14".
- megacells on the iPhone simulator (2 threads, WebGL2): activation with the
  animation, the meta display, single megaticks, running, the autosave
  restore at meta generation 3. A cold megatick of a chaotic soup takes
  seconds there; the play button therefore switches to "Pause" at once
  instead of after the first finished step.

Megacells (9 December 2026), in the Chromium pane: activation and
deactivation with the zoom animation, the meta display, a meta LWSS and a
meta Gosper glider gun running (region growth), undo and redo across
activation and deactivation, the edit lock, the autosave restore with
megacells active.

Megacells (13 December 2026), in the Chromium pane (one thread, started
without the service worker shell, which the pane refused to register): the
block stands still around a blinker, also after rewind; dissolving in the
middle of a megatick, drawing afterwards, undo and redo across all of it,
"Clear", and the real autosave restore with active and dissolved megacells.
The undo chain showed an older bug, now fixed and covered by
`tests/history-check.js`: redoing a run that an edit had ended gave the state
after that edit.

Catalog (9 December 2026): in the Chromium pane, search, filters, thumbnails,
detail view, "Open" (fitted beside the panel), "Insert" as a stamp, lexicon
links inside the panel, the About dialog with MIT, XCC and GFDL texts; in
Safari on the iOS Simulator, the bottom sheet, scrolling, "available offline"
after the background download, and "Open".

## Open checks (need real devices or the server)

1. **IONOS:** upload `build/web/` and `build/spike/` (see `README.md`), open
   `/spike/` and confirm "isolation headers present" and
   `crossOriginIsolated` are PASS. Then open the app, reload once offline
   (DevTools → Network → Offline) and check that it still starts.
2. **Safari on macOS and iOS:** spike page (note the shared memory maximum it
   reports, plan 15), install the PWA (Share → Add to Home Screen), offline
   start, the hot swap, and WebGPU or the WebGL2 fallback.
3. **Firefox and Chrome on Android:** spike page, app, touch gestures (two
   fingers pan and zoom, long press opens the menu).
4. **launchQueue:** install the PWA in Chrome, open an `.rle` file with it from
   Finder; the pattern must survive the isolation reload.
5. **Catalog on IONOS:** check that `catalog/catalog.json` is served with
   `no-cache` and the `.bin` files without `Content-Encoding`.
