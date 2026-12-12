# Research: Game of Life with WebAssembly — assessment for an offline PWA

As of: 2026-12-09 · Goal: a PWA that runs fully offline on desktop and mobile

> **Method:** We reviewed GitHub metadata (license, last push, archive status), READMEs, build files and engine code.
> The projects were **not** built and there are no benchmarks. The performance assessment is derived from algorithm and architecture.

---

## 1. Summary

| Route | Candidate | Verdict |
|---|---|---|
| **Adopt as-is** | Golly Web (GPL-2.0) or LifeViewer (GPL-3.0) | Technically possible, but both are **GPL** and **not mobile-first**. Golly Web needs a ~10 MB download and has a desktop UI. Only sensible if GPL is acceptable and mobile UX is secondary. |
| **Use as a base** | simonwep/game-of-life (MIT) | The only *permissively* licensed project that already combines **PWA + Rust/WASM + worker + OffscreenCanvas**. Inactive since 2021, raster engine only, no Hashlife. |
| **Cherry-picking** ✅ | Our own scaffold + parts of simonwep (MIT), chopikus (MIT), copy/life (BSD-2), edwinm `gol.c` (MIT) | **Recommendation.** This gives us a modern mobile UI, two engines (raster with SIMD + Hashlife), RLE import and a permissive license. |

---

## 2. Criteria

- **Features:** editor, pattern import (RLE), rules (B/S), infinite field, zoom/pan, undo, jumps across generations
- **Performance:** algorithm (naive / bit-packed / SIMD / Hashlife), threading (workers), rendering (Canvas2D / WebGL / OffscreenCanvas)
- **Mobile/PWA:** touch, download size, memory use, manifest and service worker present
- **Reusability:** code structure, clean separation of engine and UI, build toolchain
- **License:** MIT/BSD/Apache can be used freely, GPL is copyleft, *no license* means not usable
- **Maintenance:** last commit, archived or not

Scale: ★☆☆☆☆ (weak) to ★★★★★ (very good)

---

## 3. Overview

| Project | Language → WASM | Algorithm | License | Last push | PWA | Fit |
|---|---|---|---|---|---|---|
| **Golly Web** ([golly.sourceforge.io](https://golly.sourceforge.io/)) | C++ / Emscripten | QuickLife, **Hashlife** and others | GPL-2.0 | Web 4.3 (05/2024), desktop 5.0 (10/2025) | ✗ | Top features, weak on mobile |
| **LifeViewer** ([rowett/lifeviewer](https://github.com/rowett/lifeviewer)) | JS + C / Emscripten (**SIMD128**) | Raster, many rule families | GPL-3.0 | 07/2026 | ✗ | Top features, GPL |
| **simonwep/game-of-life** ([repo](https://github.com/simonwep/game-of-life)) | Rust / wasm-pack + TS | Raster (bool array) | **MIT** | 06/2021 | ✓ | **Best base** |
| **chopikus/game-of-life** ([repo](https://github.com/chopikus/game-of-life)) | Rust / wasm-pack | **Hashlife** + RLE parser | **MIT** | 01/2025 | ✗ | **Engine donor** |
| **copy/life** ([repo](https://github.com/copy/life)) | plain JS (no WASM) | **Hashlife** | **BSD-2** | 10/2020 | ✗ | Reference / porting template |
| **edwinm/game-of-life** ([repo](https://github.com/edwinm/game-of-life), [playgameoflife.com](https://playgameoflife.com/)) | C / emcc + TS | Sparse (sorted cell keys) | `gol.c`: MIT, rest: **UNLICENSED** | 12/2026 | ✓ (service worker) | UX model, code only `gol.c` |
| **benblack769/hashlife-rust** ([repo](https://github.com/benblack769/hashlife-rust)) | Rust / wasm-pack | Hashlife | **none** | 11/2024 | ✗ | read only, do not copy |
| **ManevilleF/bevy_life** ([repo](https://github.com/ManevilleF/bevy_life)) | Rust / Bevy | ECS, generic CA (2D/3D) | MIT | 12/2026 | ✗ | unsuitable (heavy) |
| **rustwasm/wasm_game_of_life** ([repo](https://github.com/rustwasm/wasm_game_of_life)) | Rust / wasm-pack | naive, 1 byte/cell or bitset | Apache-2.0/MIT | 2022, **archived** | ✗ | Teaching example |
| **AssemblyScript example** ([docs](https://assemblyscript.org/examples/game-of-life.html)) | AssemblyScript | naive, torus | MIT | 2022 | ✗ | Teaching example |
| **blaze33/way-of-life** ([repo](https://github.com/blaze33/way-of-life)) | C / emcc | naive | MIT | 12/2022 | ✗ | Teaching example |
| Other tutorial offshoots: [sn99/wasm-conway](https://github.com/sn99/wasm-conway) (Apache-2.0), [scottgriv](https://github.com/scottgriv/rust-wasm_game_of_life) (Unlicense), [rclement/life-wasm](https://github.com/rclement/life-wasm), [jlkiri](https://github.com/jlkiri/wasm-game-of-life) (MIT), [hdescobarh](https://github.com/hdescobarh/conways-wasm-react) (archived), [beejjorgensen (Go)](https://github.com/beejjorgensen/conways-life-go-wasm) (Unlicense), [kunallanjewar/wasmlife (Go)](https://github.com/kunallanjewar/wasmlife) (no license) | | mostly naive | | | ✗ | no added value |

---

## 4. Detailed assessment

### 4.1 Golly Web — the most feature-rich candidate
Golly is the community's reference simulator. The web version is an Emscripten port: `golly.wasm` (~0.7 MB) and `golly.data` (~9.4 MB, contains the pattern library).

| Features | Performance | Mobile/PWA | Reusability | License | Maintenance |
|---|---|---|---|---|---|
| ★★★★★ | ★★★★★ | ★★☆☆☆ | ★★☆☆☆ | ★★☆☆☆ | ★★★☆☆ |

- **Strengths:** Hashlife with jumps over billions of generations, QuickLife, many rules, a huge pattern library, RLE/Macrocell.
- **Weaknesses:** The UI is built for desktop with mouse and keyboard; touch support is rudimentary. There is no manifest and no service worker. The web version lags behind the desktop version (4.3 vs 5.0). The C++ code is tightly coupled to Golly (gui-web lives inside the Golly sources).
- **As-is option:** Wrap Golly Web in a PWA shell and cache all ~10 MB with a service worker. That is the fastest route to a *powerful* offline tool, but not to a good mobile app. Under GPL-2.0, the whole app must be published under the GPL.

### 4.2 LifeViewer — the best simulator for dense patterns
A plain-JS plugin (no dependencies) with **WASM acceleration in C with `-msimd128`** (`wasm/iterator.c`, `render.c`, `HROT.c`). It runs in production on conwaylife.com, the LifeWiki and Catagolue, and is actively maintained.

| Features | Performance | Mobile/PWA | Reusability | License | Maintenance |
|---|---|---|---|---|---|
| ★★★★★ | ★★★★☆ | ★★★☆☆ | ★★☆☆☆ | ★★☆☆☆ | ★★★★★ |

- **Strengths:** RLE, Life 1.05/1.06; many rule families (Generations, isotropic, LtL/HROT, …); torus, Klein bottle and sphere; editor with undo/redo; rewind; themes; camera tracking. SIMD for dense, chaotic patterns.
- **Weaknesses:** Built as an *embeddable viewer* (`<textarea>` + `<canvas>`), not as an app. The controls are dense and aimed at experts. No Hashlife, so no exponential generation jumps. The build flag `INITIAL_MEMORY=1792MB` is **a risk on mobile devices (especially iOS)** and needs testing. License GPL-3.0.
- **Base option:** Only sensible if GPL-3.0 is accepted. Then the feature set comes for free and we only build a mobile shell with a PWA layer around it.

### 4.3 simonwep/game-of-life — the best permissive base
A "supercharged" GoL: Rust engine (wasm-pack), **web worker + OffscreenCanvas**, Preact UI, manifest and PWA. MIT license.

| Features | Performance | Mobile/PWA | Reusability | License | Maintenance |
|---|---|---|---|---|---|
| ★★★☆☆ | ★★★☆☆ | ★★★☆☆ | ★★★★☆ | ★★★★★ | ★☆☆☆☆ |

- **Strengths:** Clean separation of engine (Rust, `crate/`), worker (`src/engine/worker/`) and UI. The engine API offers `next_gen`, `resize`, `load`, `set_cell`, `set_ruleset` (freely configurable B/S) and returns statistics (cells born and died) plus a graph. Further features: drawing, panning, keyboard shortcuts, export.
- **Weaknesses:** A finite grid with one bool per cell, so not bit-packed and no SIMD. No Hashlife and no RLE import. Unmaintained since 2021; the toolchain (Webpack 4/5, Babel) is outdated. According to the README, in 2021 the project ran only in Chromium. That was due to OffscreenCanvas in workers, which Safari supports by now. This needs checking.

### 4.4 chopikus/game-of-life — Hashlife engine (MIT)
Rust Hashlife with its own **RLE parser** and an architecture with a **WASM worker and a canvas worker**. The author ported the project from C++/Emscripten to Rust because parsing was too slow (over 10 s for 16 MB of RLE) and there were memory problems.

| Features | Performance | Mobile/PWA | Reusability | License | Maintenance |
|---|---|---|---|---|---|
| ★★☆☆☆ | ★★★★★ | ★★☆☆☆ | ★★★★☆ | ★★★★★ | ★★★☆☆ |

- **Strengths:** A compact API: `Universe::new(rle)`, `tick(log_times)` for jumps of 2^n generations, and `req_output(scale, viewport)` for level-of-detail output per viewport. That makes the engine usable directly as a core. Data transfer between worker and main thread was measured (~0.8 ms/MB).
- **Weaknesses:** Minimal UI with no editor and no PWA. B3/S23 only.

### 4.5 copy/life — Hashlife reference (JS, BSD-2)
No WASM, but the best-known browser implementation with Hashlife and an infinite field ([copy.sh/life](https://copy.sh/life/)).

| Features | Performance | Mobile/PWA | Reusability | License | Maintenance |
|---|---|---|---|---|---|
| ★★★★☆ | ★★★★☆ | ★★☆☆☆ | ★★★☆☆ | ★★★★★ | ★☆☆☆☆ |

- **Use:** A template for the control logic (jumps, step size, pattern search) and a second, well-tested Hashlife for comparison. The sample patterns come from the conwaylife.com archive. **Their license must be checked separately.**

### 4.6 edwinm/game-of-life (playgameoflife.com) — UX and PWA model
The project closest to our goal: actively maintained, TypeScript with web components, C core `gol.c` → `gol2.wasm`, service worker (precache including `.wasm`), manifest, tests for the WASM build.

| Features | Performance | Mobile/PWA | Reusability | License | Maintenance |
|---|---|---|---|---|---|
| ★★★☆☆ | ★★★☆☆ | ★★★★★ | ★★★☆☆ | ★☆☆☆☆ | ★★★★★ |

- **License warning:** There is no LICENSE file and `package.json` says `"UNLICENSED"`. Only the header of `src/wasm/gol.c` states MIT. **So only `gol.c` is usable**; the rest serves only as a model for UX and the service-worker strategy.
- The engine is sparse: cell coordinates are packed into 64-bit keys and sorted. That suits sparse infinite fields well, but is slower than a raster for dense patterns.

### 4.7 benblack769/hashlife-rust
A nice Hashlife in Rust (RLE, serialization, CLI and WASM viewer). **But there is no license**, so the code must not be copied; we may only read it. According to the README the project is "feature frozen".

### 4.8 bevy_life
Actively maintained and MIT-licensed, but it is a generic cellular-automaton extension for the Bevy engine. The WASM build weighs several MB and needs WebGL2/WebGPU, and every cell is an ECS entity. **Unsuitable for large fields and mobile devices.**

### 4.9 Tutorial family (rustwasm, AssemblyScript, blaze33, sn99 …)
All follow the same pattern: a fixed grid, 1 byte or 1 bit per cell, rendering via Canvas2D from WASM memory. They are useful as a **starting scaffold for the toolchain**, but add nothing functionally over the other candidates. The original tutorial (`rustwasm`) is archived.

---

## 5. License traffic light

| License | Projects | Consequence |
|---|---|---|
| 🟢 MIT / BSD-2 / Apache-2.0 / Unlicense | simonwep, chopikus, copy/life, edwinm `gol.c`, tutorials, bevy_life | freely combinable; ship the copyright notices |
| 🟡 GPL-2.0 / GPL-3.0 | Golly, LifeViewer | Adopting code means placing the **whole PWA under the GPL** and publishing the source |
| 🔴 no license / UNLICENSED | benblack769, kunallanjewar, edwinm (except `gol.c`) | **do not copy**, inspiration only |

---

## 6. Recommendation: cherry-picking architecture

```
┌──────────── PWA shell (TS, Vite + vite-plugin-pwa / Workbox) ────────────┐
│  UI: touch-first (pinch zoom, pan, drawing), pattern library, rules      │
│  Service worker: precache for app, .wasm and patterns → 100 % offline    │
└──────────────┬───────────────────────────────────────────────────────────┘
               │ postMessage / SharedArrayBuffer (if COOP/COEP possible)
┌──────────────▼──────────────── Simulation worker ────────────────────────┐
│  Rust → WASM (wasm-pack)                                                 │
│   ├─ Engine A "raster": bit-packed + WASM SIMD, any B/S rule,            │
│   │   torus/bounded  → for dense chaos, editor, small/medium fields      │
│   └─ Engine B "Hashlife": from chopikus (MIT), reference copy/life (BSD) │
│       → infinite field, huge patterns, 2^n jumps                         │
│  RLE parser: chopikus/rle_parser.rs (MIT)                                │
└──────────────┬───────────────────────────────────────────────────────────┘
┌──────────────▼──────── Render worker (OffscreenCanvas) ──────────────────┐
│  WebGL2 (fallback Canvas2D); LOD output via req_output(scale, viewport)  │
└──────────────────────────────────────────────────────────────────────────┘
```

> Note: the project plan (`Plan.md`) later replaced this sketch with a C core built by the Mandelbrot toolchain; see there.

**What we take from where:**

| Building block | Source | License |
|---|---|---|
| Worker and OffscreenCanvas architecture, engine API with rules and statistics | simonwep/game-of-life | MIT |
| Hashlife core, RLE parser, LOD output per viewport | chopikus/game-of-life | MIT |
| Hashlife comparison and control concept for jumps | copy/life | BSD-2 |
| Sparse engine (optional) | edwinm `gol.c` | MIT |
| Ideas for SIMD raster and rule variety (concept only, no code) | LifeViewer | GPL — do not copy |
| Ideas for UX, service worker and sharing via URL (concept only) | playgameoflife.com | UNLICENSED — do not copy |

**What must be built new:** a bit-packed SIMD raster engine (our own work), a mobile UI, the PWA layer, and a curated pattern library with clarified licensing.

---

## 7. Open items / next steps

1. **Decide the license goal:** Is GPL acceptable? If so, *LifeViewer as a base* becomes a serious alternative.
2. **Spike on real devices:** try Golly Web, LifeViewer and simonwep on iPhone/Android (memory, touch, OffscreenCanvas in Safari).
3. **Mini benchmark:** chopikus Hashlife against a naive or bit-packed raster engine on 1024² dense chaos and on a large metapixel pattern.
4. **Pattern provenance:** check the license of the conwaylife.com pattern files and the LifeWiki before shipping them.

---

## Sources

- https://golly.sourceforge.io/ · https://golly.sourceforge.io/Help/changes.html
- https://github.com/rowett/lifeviewer (including `wasm/Makefile`)
- https://github.com/simonwep/game-of-life
- https://github.com/chopikus/game-of-life · https://chopikus.github.io/game-of-life-explanation
- https://github.com/copy/life · https://copy.sh/life/
- https://github.com/edwinm/game-of-life · https://playgameoflife.com/ · https://deepwiki.com/edwinm/game-of-life/8-progressive-web-app-configuration
- https://github.com/benblack769/hashlife-rust · https://benblack769.github.io/posts/blog/hashlife
- https://github.com/ManevilleF/bevy_life
- https://github.com/rustwasm/wasm_game_of_life
- https://assemblyscript.org/examples/game-of-life.html
- https://github.com/blaze33/way-of-life
- https://github.com/sn99/wasm-conway · https://github.com/scottgriv/rust-wasm_game_of_life · https://github.com/rclement/life-wasm · https://github.com/jlkiri/wasm-game-of-life · https://github.com/hdescobarh/conways-wasm-react
- https://github.com/beejjorgensen/conways-life-go-wasm · https://github.com/kunallanjewar/wasmlife
- https://opensource.com/article/21/4/game-life-simulation-webassembly · https://iximiuz.com/golife/
- https://conwaylife.com/forums/viewtopic.php?p=226635
