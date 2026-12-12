# Source archives and third-party data

The build never downloads anything. Every third-party input is vendored here
with its license. Sources whose license is not documented with evidence are
not shipped (plan section 8, license gate).

## XCC (WebAssembly linker)

`toolchain/xcc/` contains exactly one unmodified upstream source archive,
copied from the Mandelbrot project. Its filename and extension are arbitrary;
extraction uses the archive's contents.

- Project: [XCC](https://github.com/tyfkda/xcc), MIT license (`XCC-LICENSE.txt`).
- Original URL: https://codeload.github.com/tyfkda/xcc/tar.gz/refs/heads/main
- Snapshot downloaded: 3 October 2026, 502,170 bytes (for Mandelbrot).
- Patch: `build-support/patches/xcc-host-only.patch` removes the WASI library
  follow-up from the native `wcc` target. Apple Clang compiles our C sources;
  `wcc` is used only as the WebAssembly object linker. The post-link tool
  `build-support/tools/wasm-threads.m` adds shared memory, passive data
  segments and the DataCount section for the threaded variant.

The upstream license is included in the generated website package.

## Pattern collections, lexicon texts and the p1 megacell

Decision of the project owner, 9 December 2026: ship sources 1 to 3 below.
Where no license is stated, the app says exactly that and names the copyright
holder ("Copyright by …"); the LifeWiki texts are used under the GFDL with its
obligations. The Hensel collection is not used: it adds nothing that the
conwaylife.com archive lacks, and its license situation is unclear.

| # | Source | Vendored as | Used for | License situation | How the app attributes it |
|---|---|---|---|---|---|
| 1 | `p1megacell.rle` by Adam P. Goucher (2008) | inside `patterns/conwaylife-all.zip`; copied unchanged into each release as `megacell.rle`; `megacell-display.rle` in each release is derived from it at build time (`build-support/tools/megacell-display.c`) | catalog; megacells (plan 7) | no license stated | "Copyright by Adam P. Goucher (2008). No license stated." |
| 2 | conwaylife.com pattern archive `all.zip` | `patterns/conwaylife-all.zip` | catalog | no license stated for the archive | per pattern: "Copyright by <author>" from the file's `#O` line (or "author not stated"), "no license stated", source link |
| 3 | LifeWiki article texts | `lifewiki/pages-*.xml`, `lifewiki/GFDL-1.2.txt` | lexicon, catalog metadata | GFDL 1.2 or later | per article: title, "LifeWiki contributors", links to the article and its history, GFDL 1.2 notice; the GFDL text is in the About dialog |
| – | Hensel collection (`lifep.zip`) | not vendored | – | public domain compilation, patterns by many authors | – |

### Files

- `patterns/conwaylife-all.zip`: https://conwaylife.com/patterns/all.zip,
  downloaded 9 December 2026 in Safari on the iOS Simulator; 8,008,699 bytes,
  SHA-256 `7c6d0348ac0a26390c91fddafd8892355701899a79c1bd0dbf88828ef3872677`.
  Its `_README_.txt` says "Database compiled on: Wed, Dec 09 2026". 8,793
  pattern files (5,117 `.rle`, 3,676 `.cells`). `p1megacell.rle` is one of
  them (701,984 bytes).
- `lifewiki/pages-1.xml` … `pages-9.xml`: MediaWiki XML exports (format
  0.11, current revision only) from
  `https://conwaylife.com/w/index.php?title=Special:Export`, downloaded
  9 December 2026 the same way. Pages 1–8 are the articles that the archive's
  patterns link to (`#C … conwaylife.com/wiki/<page>`); page 9 holds the
  targets of redirects among them. 2,282 pages in total, 1,850 of them
  articles, the rest redirects.

  | File | SHA-256 |
  |---|---|
  | pages-1.xml | `fcb6b7a6d11f7ebe8b875a4a526bfdce9cb5a096caad53b166b5b8e04a194dab` |
  | pages-2.xml | `63b44cdda50240f387ffad85ea3efef70cf68d02c8230d9a2ae83940296517f2` |
  | pages-3.xml | `63597b9208ca908bfa183ccab10685bb7de6edfe23c6f8f5f62106327b042dfa` |
  | pages-4.xml | `b7bf7496e40b25d75e1c5c7ef2dc550fb0f70714a516feec451979afb3cb361b` |
  | pages-5.xml | `e4a820f551dd29e3e91b8367a4e9512c536153ce21619a469e3ab52eb1ebe641` |
  | pages-6.xml | `a58718968a8da73152934b274ced47fdef94c989b26a0817253c92d36c9dbc94` |
  | pages-7.xml | `0a2a076773c945806897f9baa2d4eed2485bc5ce01e93c2600259ad793a94ad3` |
  | pages-8.xml | `56b17ba37cb21b96b5d0f5a098384de126ba4989d69ad89a9b55755709ee0f5c` |
  | pages-9.xml | `ab15a89706a022fce3bcb351f3dee7a246713ff8752a4b3b8a28c910cd4007bd` |

- `lifewiki/GFDL-1.2.txt`: https://www.gnu.org/licenses/old-licenses/fdl-1.2.txt,
  downloaded 9 December 2026, SHA-256
  `2652c22ba086f92e55ae4a9f9c890ad4766ffd7814a73d318e22a597edf857a4`. Shipped
  in every release and shown in the About dialog.

### GFDL obligations and how they are met

- The lexicon is a "Modified Version" of the LifeWiki articles: the packer
  (`build-support/tools/catalog-pack.m`) converts wiki markup to plain text
  and drops infoboxes, quotes, tables, images, references and navigation. The
  lexicon is released under the GFDL 1.2 or later, like its source.
- Every lexicon entry names its article and links to it and to its history
  (the list of authors) on conwaylife.com, which is also the transparent copy.
- The About dialog states the license, the modification, and contains the full
  GFDL text.

### License check, 9 December 2026

Read on conwaylife.com in Safari (iOS Simulator), plus the sources named:

- **LifeWiki texts:** https://conwaylife.com/wiki/LifeWiki:Copyrights (page
  last edited 18 January 2009): text is licensed under the GFDL, "Version 1.2
  or any later version", no invariant sections, no cover texts. Reusers must
  license derived material under the GFDL, credit the authors (a link to the
  article suffices), give access to the "transparent copy" (a link back to
  the article partially fulfils it), and include the GFDL text. The footer of
  every wiki page says "Content is available under GNU Free Documentation
  License 1.2 unless otherwise noted."
- **LifeWiki pattern pages:** pages in the wiki's `RLE:` namespace (for
  example https://conwaylife.com/wiki/RLE:Glider) carry the same GFDL footer.
- **LifeWiki pattern archive:** the files under https://conwaylife.com/patterns/
  are served outside the wiki and carry no license; a wiki search for
  "all.zip" and for a pattern-file license found nothing.
- **p1 megacell:** https://conwaylife.com/patterns/p1megacell.rle starts with
  `#C Universal stable metacell` and `#C by Adam P. Goucher (2008)`; no
  license. Golly 3.3 (Debian sources) does not ship it, and Debian's
  copyright file for Golly records no license for its pattern folder.
- **Hensel:** https://www.ibiblio.org/lifepatterns/ (Hensel's own page):
  "Both collections are in the public domain." On
  https://www.ibiblio.org/lifepatterns/lifeapplet.html he writes that most
  patterns were created by other people; he claims the arrangement.
- **Not a source here, for reference:** the Life Lexicon by Stephen Silver is
  CC BY-SA 3.0 (bitstorm.org credits page).

The decision above settles the gate for sources 1 to 3.
