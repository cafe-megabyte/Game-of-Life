# Plan v2: Game of Life PWA from scratch — Hashlife, megacells, WebGPU, offline

This is version 2 of the plan; it replaces the German v1. The changes since v1 are listed at the end.

## 0. Language and conventions (binding)

- **English everywhere except the app UI:** all documents, code, identifiers, comments, commit messages, test names, build output and log messages are written in English.
- **The app is localized to German.** UI strings live in one string table (`web/i18n.js`): English source strings, plus a complete German translation. The language follows `navigator.languages`; anything that is not German falls back to English. Numbers and dates go through `Intl`.
- No UI text is hard-coded outside `i18n.js`. A check enforces this and also verifies that every key has a German translation.
- Catalog content (pattern names, `#C` comments, LifeWiki texts) stays in English and is marked `lang="en"` in the German UI.
- The earlier German documents have already been replaced: the research is now `docs/research.md`, and this plan replaces the German v1.

## 1. Context

The research (`docs/research.md`) found no project we could adopt as-is, so we build our own. We take ideas from the 20 reviewed projects, but no code from GPL or unlicensed sources. Architecture, toolchain and auto-update come from our own project `~/Desktop/Mandelbrot`.

**Project folder:** `/Users/admin/Desktop/Game of Life`
**License of our code:** MIT (`LICENSE`). Third-party data keeps its own license (see 8).
**Hosting:** IONOS shared hosting (Apache) on the user's own domain, over HTTPS. Deployment is a manual SFTP upload of the built site folder.

## 2. Goal

A PWA that runs fully offline on desktop and mobile. It is **desktop-first** (mouse and keyboard), but every feature can also be reached on mobile. It includes:

- Hashlife as the main engine, with an optimized hot path: SIMD, all cores, work stealing.
- A raster engine with a CPU-SIMD backend and a WebGPU backend.
- A p1 megacell mode with zoom animation and speed coupling.
- A large pattern catalog with a lexicon.
- Opening and saving files.
- Light and dark mode.

## 3. Decisions

| Topic | Decision |
|---|---|
| Engines | Hashlife plus a raster engine with two backends: WebGPU compute (primary) and CPU WASM SIMD (fallback). The app picks one automatically; the user can override. Both raster backends give bit-identical results. |
| Rules | Life-like B/S rules without B0 in every engine. B0 is out of scope for v1, including as a megacell meta rule. |
| Reverse | Life is not reversible, so "reverse" means rewinding recorded history. You can't rewind past the start of the current run segment, and the UI shows that limit. |
| Undo model | Golly model, see 6.2. |
| Editing while running | Every edit pauses the simulation first. |
| History on the raster engine | The raster engine turns its state into a quadtree root at keyframes; rewind works on both engines (see 4.3). |
| GPU placement | The render worker owns the only `GPUDevice` and runs both rendering and the GPU raster compute, so there is no readback per frame. |
| Auto-update | The new version is swapped in only when the app is idle (see 5.3). Otherwise a quiet "Update ready" indicator appears. |
| Mobile | Explicit tool modes (Move / Draw / Select). One finger acts according to the active tool; two fingers always pan and zoom. Long press opens the context menu. The palette becomes a bottom sheet. |
| Catalog | LifeWiki pattern archive and the Hensel collection, but only once the license gate has passed (see 8). No self-enumerated objects. Patterns with unsupported rules are filtered out at build time, using the core's own rule parser. |
| Lexicon | LifeWiki texts, in English. |
| Soups | Our own scheme, not compatible with apgsearch (see 9.4). |

## 4. Reused from Mandelbrot (verified)

| Building block | Files in `~/Desktop/Mandelbrot` | Changes |
|---|---|---|
| Offline build without Node/npm/Emscripten: Apple clang `--target=wasm32 -O3 -msimd128`, one translation unit, XCC `wcc` as linker, network-less sandbox, snapshot cache, release UUID, `offline-resources.json` | `Makefile`, `build-support/scripts/build.sh`, `vendor/toolchain/xcc/`, `build-support/patches/xcc-host-only.patch`, `vendor/SOURCE_ARCHIVES.md` | New file lists and names. Variants `scalar`/`simd` become `simd`/`simd-threads`. Add the new host tools (see below). The build also writes `.htaccess` (see 5.4). |
| Host tools in Objective-C | `build-support/tools/{server,js-runner,site-assets,package-check,fixtures}.m` | `server.m` also sends COOP/COEP/CORP, like `.htaccess` does. |
| Auto-update: the shell checks the offline package; the service worker fetches the whole release, verifies it, calls `skipWaiting`/`clients.claim` and reports `offline-ready`; hot swap via `app.start(root)`/`dispose()`; checks every 5 min and on visibility/online/pageshow | `web/index.html`, `web/service-worker.js`, contract in `web/app.js` | See 5.3 and 5.4: COOP/COEP injection as a safety net, idle-only swap, state handover, content-addressed catalog. |
| Pull job queue with adaptive splitting | `web/tile-queue.js` | Concept only. Real work stealing does **not** exist in Mandelbrot; it is written new in C (see 4.2). |
| WebGPU in a worker with OffscreenCanvas | `web/preview-worker.js` (`initializeGPU`) | Adopted. The render worker additionally runs the raster compute. |
| Navigation (wheel, pinch, Safari gestures), resize | `web/navigation.js`, `web/resize-scheduler.js` | Adopted; extended with tool modes for touch. |
| Menu and dialogs | `web/menu.js` | Becomes the context menu and command palette. Mandelbrot's inline EN/DE ternaries are **not** adopted; all strings go through `i18n.js`. |
| PNG with metadata, MP4 video (WebCodecs, OPFS), sRGB | `web/image-export.js`, `png-metadata.js`, `png-worker.js`, `srgb-profile.js`, `video-export.js`, `video-plan.js`, `mp4-muxer.js` | The PNG metadata carries the pattern (RLE, or MC when large). PNG import reads it back. |
| Overview ("where am I") | `web/overview.js` | Becomes the minimap. |
| Test structure: native C checks, js-runner checks, browser test pages, `make check` / `make bench` | `tests/`, `build-support/scripts/check.sh` | Same scheme. |

**Not adopted:** Mandelbrot's worker cap of 16. Its reason (one deep reference per worker) doesn't apply here; the limit is measured in milestone 2.

## 5. Platform layer

### 5.1 Toolchain extension for WASM threads (go/no-go spike first)

**Finding:** the XCC linker only writes memory as `limits (no maximum)` (`wasm_linker.c:758`). Shared or imported memory and passive data segments are missing.

**Solution:** a new host tool, `build-support/tools/wasm-threads.m`, rewrites the module after linking:

- Memory becomes `import env.memory` with the `shared` flag (0x03), min, and **max = 65536 pages**. JS provides a memory with a smaller, device-dependent maximum; that is valid because the provided maximum must not exceed the declared one.
- Data segments become passive. The tool adds a **DataCount section**, which `memory.init` / `data.drop` require. An exported `init_memory()` runs exactly once, guarded by an atomic flag.
- `__stack_pointer` is exported as a mutable global. Each worker instance sets its own stack region.

Compile with `-matomics -mbulk-memory -msimd128`.

Rules for the core:

- No `thread_local`.
- No mutable initialized globals.
- **No libc `malloc`.** All memory (node arena, hash table, deques, history, scratch) is partitioned statically at init from the shared memory.

**JS side:** `new WebAssembly.Memory({shared: true, initial, maximum})`. The maximum is 4 GiB on desktop and smaller on mobile; the exact iOS value is measured in milestone 0, starting at 1 GiB.

**Fallback without cross-origin isolation:** a single worker without threads (variant `simd`). It does the same work, only slower. The render worker gets extracted tiles as transferables instead of reading a `SharedArrayBuffer`.

**Gate:** Atomics, `wait`/`notify`, separate stacks and the large shared maximum work in Chrome, Safari (macOS and iOS), Firefox and Chrome on Android. The XCC linker also has to pass the atomic opcodes (0xFE prefix) through unchanged.

### 5.2 Worker topology

- **Main thread:** UI only; it never blocks.
- **Coordinator worker:** serves the engine API, owns the scheduler and the GC safe points, and does not compute itself.
- **Compute workers:** `max(1, hardwareConcurrency − 2)`. They run Hashlife, the CPU raster and viewport extraction through the work-stealing pool. The upper bound is measured in milestone 2.
- **Render worker:** OffscreenCanvas plus the single `GPUDevice` (WebGPU, falling back to WebGL2). It runs rendering and the GPU raster compute.

### 5.3 Auto-update and hot swap

- Update checks work as in Mandelbrot.
- **The swap only happens when idle:** simulation paused, no export running, no gesture or edit in progress.
- **Swap order:** first serialize the state (current root as `.mc`, view, settings), then dispose the old engine completely (terminate the workers, release the memory), then start the new one with `start(root, {restore})`. That way old and new shared memory never exist at the same time.
- History and the undo stack are dropped during the swap.
- When not idle, a quiet "Update ready" indicator appears, and the user can apply the update themselves.
- **Content-addressed catalog:** the catalog lives in `catalog/<content-hash>/`. On update it is carried over from the old cache instead of being downloaded again.

### 5.4 Cross-origin isolation on IONOS

- The build writes an `.htaccess` file containing:
  - `Header set Cross-Origin-Opener-Policy same-origin`
  - `Cross-Origin-Embedder-Policy require-corp`
  - `Cross-Origin-Resource-Policy same-origin`
  - MIME types `application/wasm` and `application/manifest+json`
  - `Cache-Control: no-cache` for `index.html`, `service-worker.js` and `offline-resources.json`
  - long caching for content-hashed files
  - an HTTPS redirect
- **Safety net:** the service worker injects COOP/COEP into cached responses. If `crossOriginIsolated` is still missing, the page reloads once.
- **Before that reload**, files from `launchQueue` are stored as `FileSystemHandle`s in IndexedDB and reopened afterwards.
- **Gate (milestone 0):** on the real IONOS host, `mod_headers` is active, the headers arrive, and `crossOriginIsolated === true`.

## 6. Engines

### 6.1 Hashlife core (C, `core/hashlife.c`) — hot path

**Nodes** are 32-byte aligned slots in the shared arena:

- 4 child indices (u32)
- result plus epoch (one 64-bit word, written with a single atomic store)
- level (u8) and flags
- population (u64, saturating)

**Leaves** are 16×16 cells (256 bits) and also fill one 32-byte slot. Leaves and nodes are the same **size** but **not** the same layout. Whether a slot is a leaf follows from the parent's level (children of level 5 are leaves).

**Immutability:** the children never change after a node is published. Result and population are idempotent caches. They are written atomically and may be computed by several workers at once.

**Base case (hottest path):** a level-5 node (32×32, four leaves) is advanced up to 8 generations, and its centre 16×16 leaf is the result.

- Bit-sliced full adders on `v128`. One row is one 32-bit lane (4 rows per vector).
- **Horizontal neighbours come from bit shifts within a lane** (`i32x4.shl`/`shr_u`). **Vertical neighbours come from adjacent rows** (shuffles across lanes, or loads at a row offset).
- Up to 8 generations stay in registers, with a shrinking border.
- B3/S23 has its own fast path. Other B/S rules use bit-sliced comparison against masks.
- The CPU raster uses **the same kernel** (see 6.3).

**Hash consing:**

- Open addressing with linear probing.
- The table has a fixed power-of-two size, at least twice the arena's node capacity, so it never resizes while workers run.
- The hash mixes the 4 child indices for nodes and the 256 bits for leaves.
- Lock-free insert via `atomic.cmpxchg`.
- Nodes are allocated in per-worker chunks, so allocation has no contention.

**Variable step size 2^k:**

- A result is valid only if its epoch matches. Changing k bumps the epoch in O(1), without a flush.
- **The epoch only matters for levels with L−2 > k.** At lower levels the result is always the maximal step and doesn't depend on k.
- Steps that aren't a power of two are split across several frames by the scheduler.
- Changing the rule bumps a separate rule epoch, which invalidates all results.

**Bounds:**

- k ≤ 60, and the root level is capped so that absolute coordinates fit in i64.
- C stores the generation as u64 and coordinates as i64. JS uses `BigInt` for both.
- The GPU only gets values relative to the viewport.

**Parallelism with work stealing:**

- Every compute worker has a Chase–Lev deque in shared memory.
- The recursion (9 + 4 subtasks) runs as fork-join with atomic join counters, in continuation-passing style with no blocking waits.
- Idle workers steal the oldest, and therefore largest, tasks. That covers "4 are done and 1 is still computing, so it hands off work".
- Below a cutoff level (measured, roughly 9–11) a worker computes serially.
- Two workers may compute the same node at the same time. That is correct, because results are idempotent.
- Idle workers block with `memory.atomic.wait32`.

**GC:**

- Mark and sweep starts when the arena is more than 75 % full.
- It runs at a **safe point**: the coordinator stops new tasks, and viewport extraction pauses as well.
- **Roots:** the current state, history keyframes, the undo stack, the clipboard, megacell templates, and the root the renderer is using.
- Marking runs in parallel on the same scheduler.
- **Cached results are weak:** marking doesn't follow them. After the sweep, every survivor whose result was freed has its result cleared.
- Afterwards the hash table is rebuilt.

**Toggling a single cell:** path copy in the tree, O(level).

**Parsers and writers in C (`core/formats.c`):**

- Read: RLE, Macrocell (`.mc`), Life 1.05, Life 1.06, `.cells`.
- Write: RLE, `.mc`, Life 1.06, `.cells`.
- A file with an unsupported rule fails with a clear error code. The UI shows a localized message.

**Rule parser (`core/rules.c`):** the single source of truth for which rules are supported. Both the engine and the catalog build use it (see 8).

### 6.2 History and undo (Golly model)

- **Run segment:** starts at the last edit or load (generation G0). While it runs, the history records roots, thinned to keyframes within a memory budget. Gaps are recomputed forward and cached.
- **Rewind and scrub** work within the current segment, back to G0 but not earlier. The UI shows that limit.
- **The undo stack** holds edits and runs:
  - Edits are cell toggle, drawing, paste, clear, random fill, rotate and mirror, rule change, loading a file, and turning megacells on or off.
  - A run is the step from G0 to G_end. Undoing a run goes back to G0; redo goes forward to G_end.
- **Editing** first pauses the simulation. Editing at generation G (also after scrubbing back) cuts the future of the segment, pushes an undo entry and starts a new segment.
- Undo and redo are cheap because roots are immutable.

### 6.3 Raster engine (CPU SIMD + WebGPU compute)

- **Tiles are 16×16** (the same as a leaf). In each pass, a tile's 32×32 window is built from its 3×3 neighbourhood and goes through the shared kernel, which advances up to 8 generations per pass. Only active tiles are processed (change flags).
- **CPU:** runs in parallel on the work-stealing pool.
- **WebGPU:** WGSL compute in the render worker, on bit-packed `u32` rows with ping-pong buffers. One shader is generated per rule from a template. It renders straight from the buffer; readback happens only at keyframes, on engine switch and on save.
- **Bounded extent:** the raster field has a maximum size, depending on the device and the GPU limits. If an unbounded pattern reaches the edge of the raster, the app switches back to Hashlife.
- **Torus and bounded grids:** run on the raster engine only; the engine is fixed while they are active. Megacells on a torus are not supported.
- **History (decided):** at keyframes, every N generations, the raster turns its state into a quadtree root (in parallel; the GPU reads back only for keyframes). Intermediate states are recomputed from the nearest keyframe.
- **Automatic selection with hysteresis** (measured thresholds and a minimum dwell time):
  - Small steps, a dense active area and a low Hashlife cache hit rate lead to the raster, on the GPU when available.
  - Large jumps, sparse or periodic patterns and megacells lead to Hashlife.
  - Converting between quadtree and raster runs in parallel.
- **Cell age and trails:** the raster keeps a `u8` age buffer (on the GPU). With Hashlife, trails exist only as a screen effect (a fading texture). When the engine switches to the raster, all live cells start at age 0.

### 6.4 Renderer (WebGPU, fallback WebGL2)

- **Viewport extraction** runs in parallel tiles on the compute pool and writes to a shared tile buffer:
  - at ≥ 1 px per cell: bit tiles;
  - below that: density (population per pixel) from the cached node populations.
  - The cost scales with the number of pixels, not the number of cells.
- The shader scales and **rotates** the last extracted textures right away, while extraction catches up asynchronously (Mandelbrot's preview principle).
- Grid lines when zoomed in.
- Light and dark palettes as uniforms; themes, age colouring and trails.
- **HUD:** generation, population (shown as "≥ …" when saturated), step 2^k, generations/s, engine, memory.

## 7. Megacells (p1)

**Facts from LifeWiki, still to verify in the milestone 5 spike (not treated as fact until then):**

- 32768×32768, period 2^24, rotated 45°.
- Programmable for any Moore rule through a table of 512 eaters.
- The state boat sits under label "8"; boats 0–7 hold the neighbour states.
- Source: `p1megacell.rle`, vendored once the license gate has passed.

**Basics:**

- The megafied universe always runs B3/S23 internally; the user's rule becomes the meta rule.
- **While megacells are active, the rule is locked.** To change it, turn megacells off first.
- B0 meta rules are out of scope for v1.

**Megafying:**

- Load the template once and program it for the current rule.
- Each megacell gets the boats for its 3×3 neighbourhood. The up to 512 variants are built on demand as Hashlife nodes; shared subtrees keep the memory cost low.
- **Background (decided):** around the meta bounding box there is always a margin of at least 2 OFF megacells. At megatick boundaries the margin grows with the pattern. Thanks to hash consing this is cheap.
- The exact lattice vectors and boat positions are derived from the RLE and locked down by a test.

**Meta display:**

- At ≤ 1 px per megacell, the renderer reads the state boat of each megacell (O(level) per probe).
- Probes are read only at megatick boundaries. If the current generation isn't on a boundary, the renderer uses the root of the most recent boundary, which is kept in the history.
- It produces the same picture as before activation. Density and meta display cross-fade.

**Activation animation:**

- Zoom out by the lattice spacing plus a 45° rotation, with easing (about 2–3 s).
- The target speed rises geometrically with the zoom: `v(z) = v0 · 2^(24 · log z / log S)`, where z is the current zoom-out factor and S the final one.
- At the end the target is one meta-generation per tick.
- **Priority (decided): the animation keeps its timing.** Zoom and rotation are driven by time; the speed coupling is only a target. If the engine can't keep up, the actual speed drops, and the HUD shows it.

**Interactive zoom with active megacells:** the same coupling applies continuously, clamped to [v0, v0·2^24] and quantized to powers of two.

**Deactivation:** read the meta states, take them over as a cell pattern, and run the animation in reverse.

## 8. Catalog

- **License gate (before vendoring):** the license of every source (LifeWiki archive, Hensel collection, `p1megacell.rle`, LifeWiki texts) is documented with evidence in `vendor/SOURCE_ARCHIVES.md`. Sources that remain unclear are not shipped.
- **New host tool `build-support/tools/catalog-pack.m`:**
  - It reads the vendored archives in `vendor/patterns/`.
  - It links `core/rules.c` and `core/formats.c` natively. **It keeps exactly the patterns whose rule the core accepts**, so extending the core extends the catalog without other changes.
  - It writes a report of dropped patterns (with reasons) and the catalog size.
  - Output is `catalog/<hash>/`:
    - `index.json` with name, type, period, speed, discoverer, year, size, search terms, and license/source;
    - gzip packs with RLE, unpacked via `DecompressionStream`.
- **Lexicon:** LifeWiki texts in English, linked to the patterns, with attribution and links.
- **Offline (decided):** the app first becomes offline-ready without the catalog. Then the catalog downloads completely in the background, with a progress indicator. The size budget is measured at pack time and documented.
- **UI:**
  - search, and filters by type and period;
  - thumbnails, rendered on first display and cached in OPFS;
  - drag and drop of a pattern onto the field as a stamp.
- **License page:** attribution, the GFDL text and the MIT text.

## 9. Features

### 9.1 Controls

- Play/pause, single step, step back (history), and rewind/scrub.
- Logarithmic speed, from generations/s up to 2^k per frame ("hyperspeed").
- "Go to generation" and "Fit to pattern".

Default shortcuts. All of them are listed in the command palette; only their labels are localized.

| Key | Action |
|---|---|
| Space | Play/pause |
| N | Step forward |
| B | Step back |
| + / − | Faster / slower |
| M | Megacells on/off |
| F | Fit to pattern |
| G | Go to generation |
| Arrow keys | Pan |
| 1 / 2 / 3 | Tools Move / Draw / Select |
| Cmd/Ctrl+K | Command palette |
| Cmd/Ctrl+Z, Shift+Cmd/Ctrl+Z | Undo, redo |
| Cmd/Ctrl+C / X / V | Copy, cut, paste |
| Delete | Clear selection |

### 9.2 Files

- **Open:**
  - File System Access API, with `<input>` as the fallback;
  - drag and drop;
  - pasting RLE text from the clipboard;
  - `file_handlers` + `launchQueue` in the manifest, for `.rle`, `.mc`, `.lif`, `.life`, `.cells` and `.png`.
- **Readable formats:** RLE, `.mc`, Life 1.05, Life 1.06, `.cells`, and PNG with an embedded pattern.
- **Save:** RLE, `.mc`, `.cells`, Life 1.06 and PNG (with the pattern embedded). `.mc` is preselected for large patterns (RLE estimate > 1 MB) or active megacells; the user can change the choice.
- **Autosave** to OPFS: the current root as `.mc`, plus view and settings. It runs on pause, on `visibilitychange` to hidden, and every 30 s while running. The session is restored on start.

### 9.3 Selection and editing

- Rectangle selection.
- Copy, cut and paste, internally and as RLE via the system clipboard. The default paste mode is OR; Copy and XOR can be chosen.
- Rotate and mirror.
- Random fill; clear inside or outside the selection.
- Pen, line and rectangle tools.
- Undo and redo (see 6.2).
- Every edit pauses the simulation first.

### 9.4 Random soups

- A seed string is hashed (64-bit FNV-1a) and fed through SplitMix64 into xoshiro256**.
- Settings: size and density.
- Symmetries in our own notation:
  - C1: none
  - C2: 180° rotation
  - C4: 90° rotation
  - D2: mirror on the vertical axis
  - D4: mirror on both axes
  - D8: all eight symmetries
- Not compatible with apgsearch or Catagolue.

### 9.5 Analysis

- Oscillator and spaceship detection: each generation is **re-anchored at its bounding box** before comparison, because raw root comparison fails when the pattern has moved. Reports period, displacement and speed.
- Population graph.
- Camera follow.

### 9.6 Appearance, export and sharing

- Cell age and themes. Light and dark via `color-scheme` and CSS variables (system / light / dark); the GPU palettes follow.
- Export as PNG and MP4, including the megacell zoom, rendered offline frame by frame. Fullscreen is a UI feature, not an export.
- **Share via URL:**
  - Small patterns go into the fragment, compressed (`CompressionStream` deflate-raw + base64url, up to about 2 KB). Larger patterns can only be shared as a catalog ID; otherwise the UI shows a message.
  - The URL also carries view, rule and generation.

## 10. User interface

- **Desktop:**
  - full-screen canvas and a slim toolbar;
  - a right-click context menu that depends on what is under the cursor (cell, selection, empty space);
  - a searchable command palette with all actions and shortcuts;
  - the catalog as a side panel, and a minimap.
- **Mobile:**
  - tool modes Move / Draw / Select;
  - tapping in Draw mode toggles a cell;
  - two fingers pan and zoom;
  - long press opens the context menu;
  - the palette becomes a bottom sheet.
- **Language:** see section 0.

## 11. Project structure (selection)

- `core/`: `hashlife.c`, `kernel_simd.h` (base case), `sched.c` (work stealing), `raster.c`, `rules.c`, `formats.c`, `megacell.c`, `arena.c`
- `web/native/wasm-adapter.c`: the single translation unit
- `web/`:
  - shell `index.html`, `service-worker.js`, `app.js`, `i18n.js`;
  - workers: `coordinator-worker.js`, `compute-worker.js`, `render-worker.js` (WebGPU/WebGL2 plus GPU raster), `gpu-raster.wgsl.js`;
  - UI: `navigation.js`, `tools.js`, `palette.js`, `context-menu.js`, `catalog.js`;
  - features: `files.js`, `megacell-animation.js`, `share-url.js`, and the export modules from Mandelbrot.
- `build-support/`: scripts and tools from Mandelbrot, plus `wasm-threads.m`, `catalog-pack.m` and the `.htaccess` template
- `vendor/`: XCC, plus the pattern archives with their licenses
- `tests/`, `docs/NOTES.md`, `docs/research.md` (the English research document), `LICENSE` (MIT)

## 12. Milestones

0. **Foundation and spike.** Adopt the toolchain. Build `wasm-threads` (including DataCount). Set up COOP/COEP in the service worker, `server.m` and `.htaccess`. Run the thread test in Chrome, Safari (macOS/iOS), Firefox and Chrome on Android. Measure the iOS memory maximum. Run the IONOS header test. **Gate.**
1. Single-threaded Hashlife with the SIMD kernel, rule parser and formats; native reference tests.
2. Parallelism: work stealing, lock-free hash, GC with safe points; benchmarks; measure the worker cap and the cutoff level.
3. Renderer (render worker with `GPUDevice`), navigation, tool modes, controls, history and undo (Golly model), cell toggling, light/dark, `i18n.js` (EN + DE) from the start, PWA and auto-update (idle-only swap).
4. Raster engine (CPU, plus GPU in the render worker), raster keyframes, automatic selection with hysteresis, rules, torus and bounded grids.
5. Megacells: verify the facts, derive the geometry, dynamic margin, animation, meta display.
6. Files (including PNG import and `launchQueue` across the reload), license gate, catalog with rule filter, lexicon.
7. Editing, analysis, soups, age and themes, export, sharing URL, palette, context menu, mobile UI.
8. Hardening: offline and update tests, performance baselines, documentation, IONOS deployment.

## 13. Risks

- **Thread support in the XCC linker:** handled by the post-link tool; gate in milestone 0.
- **iOS memory with shared memory:** smaller maximum, measured in milestone 0; memory grows on demand.
- **IONOS shared hosting:** `mod_headers` or `.htaccess` might not be allowed. Fallback: service-worker injection plus one reload (the first visit runs without threads).
- **Megacell facts and geometry:** taken from LifeWiki, not yet verified; derived empirically in milestone 5 and locked down by tests.
- **Megacell speed:** with chaotic meta patterns the target speed may not be reachable; the animation keeps its timing anyway (see 7).
- **Pattern licenses:** if the gate fails, the catalog shrinks; sources that stay unclear are not shipped.
- **Catalog size:** measured at pack time; it downloads in the background after offline-ready.
- **Engine switching:** cost and flicker are kept in check by hysteresis; age colouring resets to 0 on a switch to the raster.

## 14. Verification

**`make check`:**

- Hashlife against a naive reference in C: random soups, many generations, every step 2^k, rules, edges.
- Raster CPU = raster GPU = Hashlife, bit for bit.
- Formats round-trip (RLE, MC, 1.06, cells); 1.05 and PNG import read correctly.
- Unsupported rules produce the right error.
- Known periods: Gosper gun p30, pulsar p3, glider c/4.
- Megacells: a megafied blinker and glider show the expected phases in the meta readout after n·2^24 generations; the margin grows with a growing meta pattern.
- History forward and backward is consistent on both engines (raster keyframes included).
- Undo model: undoing a run returns to G0; an edit cuts the future; redo works.
- GC under concurrent extraction leaves no dangling indices.
- Catalog filter: unsupported patterns are removed and supported ones kept; adding a rule to `rules.c` makes more patterns pass.
- i18n: every key has a German translation; no hard-coded UI strings.

**`make bench`:**

- Kernel time in ns per 32×32 block; generations/s for reference patterns (breeder, metapixel, soups).
- Scaling over 1…N workers, with steal statistics.
- Regression rule as in Mandelbrot: run A/B alternately and accept no regression.

**Browsers:**

- Chrome, Safari, Firefox, iOS Simulator and Chrome on Android:
  - install the PWA;
  - go offline (DevTools);
  - `crossOriginIsolated` is on, or the fallback works;
  - the hot swap happens only when idle and keeps the pattern;
  - a file opened via `launchQueue` survives the isolation reload.
- Light and dark via `prefers-color-scheme` emulation.
- German and English via the browser language.
- On the IONOS host: the headers are present, and the app works offline after the first visit.
- Megacell animation, checked visually: the first and last frames match, the timing holds, and the HUD shows the actual speed.

## 15. Open items to verify (not decisions)

- p1 megacell facts (size, period, rotation, eater table, boat labels).
- Licenses of the LifeWiki archive, the Hensel collection, `p1megacell.rle` and the LifeWiki texts.
- IONOS: `mod_headers` available, `.htaccess` allowed, HTTPS active.
- Maximum shared memory on iOS Safari and macOS Safari.
- The XCC linker passes atomic opcodes through.
- Catalog size after filtering.
- App name, icons and manifest ID (working title: "Game of Life").

## Changes since v1

- **Added:** the language rule (section 0), license, hosting, worker topology, the undo model, history on the raster engine, GPU placement, the idle-only hot swap, the megacell margin, speed priority and rule lock, the catalog rule filter and size strategy, the lexicon source, a precise file format list, soups, editing while running, and the shortcut table.
- **Fixed:**
  - SIMD neighbour directions;
  - leaf and node layout;
  - the scope of "immutable";
  - which levels the epoch affects;
  - GC with weak results and safe points;
  - no malloc in the core;
  - the DataCount section;
  - 16×16 raster tiles;
  - the bounded raster extent;
  - BigInt coordinates and generation;
  - bounding-box re-anchoring for oscillator detection;
  - the fallback without SAB;
  - `launchQueue` across the reload;
  - the worker cap.
- **Removed:** self-enumerated objects, Mandelbrot's inline i18n, the incorrect Golly justification for torus on raster only, and "fullscreen" as an export.
- **Marked as unverified:** the megacell facts and the pattern licenses.
