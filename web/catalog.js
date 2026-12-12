// Pattern catalog and lexicon (plan 8).
//
// The build writes catalog/<id>/ (index, lexicon and RLE packs, gzip data in
// .bin files) and catalog/catalog.json, which names the current id. Once the
// app runs (it is offline-ready by then), the store downloads the whole
// catalog into its own Cache Storage entry in the background; the service
// worker never deletes it. Files are unpacked with DecompressionStream.
import {t, formatInteger} from './i18n.js';

const CACHE_PREFIX = 'gol-catalog-';
const CURRENT_KEY = 'gol-catalog-id';
const WIKI = 'https://conwaylife.com/wiki/';
const PATTERNS = 'https://conwaylife.com/patterns/';
export const TYPES = ['oscillator', 'stilllife', 'spaceship', 'gun', 'puffer', 'breeder', 'methuselah', 'conduit',
  'reflector', 'sawtooth', 'agar', 'synthesis', 'other'];
const PERIODS = [
  {value: '1', test: p => p === 1}, {value: '2', test: p => p === 2}, {value: '3', test: p => p === 3},
  {value: '4', test: p => p === 4}, {value: '5-15', test: p => p >= 5 && p <= 15},
  {value: '16-60', test: p => p >= 16 && p <= 60}, {value: '61+', test: p => p > 60},
];

async function gunzip(response) {
  const stream = response.body.pipeThrough(new DecompressionStream('gzip'));
  return JSON.parse(await new Response(stream).text());
}

export function wikiUrl(title) { return WIKI + encodeURIComponent(title.replace(/ /g, '_')); }
export function historyUrl(title) {
  return `https://conwaylife.com/w/index.php?title=${encodeURIComponent(title.replace(/ /g, '_'))}&action=history`;
}

// ---- Store ------------------------------------------------------------------------------

export function createCatalogStore(base) {
  const manifestUrl = new URL('catalog.json', base).href;
  let manifest = null, downloading = null, indexPromise = null, lexiconPromise = null;
  const packs = new Map(), packTexts = new Map();
  const listeners = new Set();
  const progress = {state: 'idle', done: 0, total: 0};
  const emit = () => { for (const f of listeners) f({...progress}); };

  async function loadManifest() {
    if (manifest) return manifest;
    try {
      const response = await fetch(manifestUrl, {cache: 'no-cache'});
      if (response.ok) {
        const m = await response.json();
        if (/^[0-9a-f]{16}$/.test(m.id) && Array.isArray(m.files)) manifest = m;
      }
    } catch { /* offline: use the last complete download */ }
    if (!manifest) {
      const id = localStorage.getItem(CURRENT_KEY);
      if (id) {
        const stored = await (await caches.open(CACHE_PREFIX + id)).match(manifestUrl);
        if (stored) manifest = await stored.json();
      }
    }
    if (!manifest) throw new Error('catalog unavailable');
    return manifest;
  }
  const fileUrl = (m, path) => new URL(`${m.id}/${path}`, base).href;

  // One file, from the cache or the network (then cached).
  async function file(path) {
    const m = await loadManifest();
    const cache = await caches.open(CACHE_PREFIX + m.id);
    const url = fileUrl(m, path);
    const size = m.files.find(f => f.path === path)?.size;
    let response = await cache.match(url);
    if (response) return response;
    response = await fetch(url);
    if (!response.ok) throw new Error(`catalog file ${path}: ${response.status}`);
    const bytes = await response.arrayBuffer();
    if (bytes.byteLength !== size) throw new Error(`catalog file ${path}: incomplete`);
    await cache.put(url, new Response(bytes));
    return new Response(bytes);
  }

  // Downloads every file that is not cached yet; then drops older catalogs.
  function download() {
    if (downloading) return downloading;
    downloading = (async () => {
      const m = await loadManifest();
      const cache = await caches.open(CACHE_PREFIX + m.id);
      progress.state = 'downloading'; progress.total = m.bytes; progress.done = 0; emit();
      for (const f of m.files) {
        if (!await cache.match(fileUrl(m, f.path))) await file(f.path);
        progress.done += f.size; emit();
      }
      await cache.put(manifestUrl, new Response(JSON.stringify(m), {headers: {'Content-Type': 'application/json'}}));
      const first = localStorage.getItem(CURRENT_KEY) !== m.id;
      try { localStorage.setItem(CURRENT_KEY, m.id); } catch { /* private mode */ }
      for (const name of await caches.keys())
        if (name.startsWith(CACHE_PREFIX) && name !== CACHE_PREFIX + m.id) await caches.delete(name);
      progress.state = 'ready'; emit();
      return first;
    })().catch(error => {
      downloading = null;
      progress.state = 'error'; emit();
      throw error;
    });
    return downloading;
  }

  return {
    progress: () => ({...progress}),
    subscribe(f) { listeners.add(f); return () => listeners.delete(f); },
    download,
    index() {
      indexPromise ??= file('index.bin').then(gunzip).then(data => {
        for (const e of data.entries) {
          e.periodNumber = e.t === 'stilllife' ? 1 : parseInt(e.p, 10) || 0;
          e.search = fold([e.n, e.id, e.k, e.d, e.a, e.v].filter(Boolean).join(' '));
        }
        return data.entries;
      }).catch(error => { indexPromise = null; throw error; });
      return indexPromise;
    },
    lexicon() {
      lexiconPromise ??= file('lexicon.bin').then(gunzip).catch(error => { lexiconPromise = null; throw error; });
      return lexiconPromise;
    },
    async pattern(entry) {
      if (!packs.has(entry.pk)) {
        const p = file(`pack-${entry.pk}.bin`).then(gunzip).then(texts => { packTexts.set(entry.pk, texts); return texts; });
        packs.set(entry.pk, p);
        p.catch(() => packs.delete(entry.pk));
      }
      return (await packs.get(entry.pk))[entry.f];
    },
    // The pattern text if its pack is already unpacked (drag and drop needs
    // the data synchronously).
    patternNow(entry) { return packTexts.get(entry.pk)?.[entry.f] ?? null; },
  };
}

export function fold(text) { return text.toLocaleLowerCase().normalize('NFD').replace(/\p{M}/gu, ''); }

// ---- Thumbnails --------------------------------------------------------------------------

// Live cells of an RLE or plaintext pattern, calling cell(x, y) for each.
// Returns false when the pattern is too large to draw quickly.
function cells(text, cell) {
  if (/^\s*[.O!]/m.test(text) && !/^x\s*=/m.test(text)) {
    let y = 0;
    for (const line of text.split(/\r?\n/)) {
      if (line.startsWith('!')) continue;
      for (let x = 0; x < line.length; ++x) if (line[x] === 'O' || line[x] === '*') cell(x, y);
      ++y;
    }
    return true;
  }
  const header = /^x\s*=\s*(\d+)\s*,\s*y\s*=\s*(\d+)/m.exec(text);
  if (!header) return false;
  const body = text.slice(header.index).replace(/^.*\n/, '');
  let x = 0, y = 0, n = 0, count = 0;
  for (let i = 0; i < body.length; ++i) {
    const c = body.charCodeAt(i);
    if (c >= 48 && c <= 57) { n = n * 10 + c - 48; continue; }
    const run = n || 1; n = 0;
    if (c === 98 || c === 46) x += run;                       // b .
    else if (c === 36) { y += run; x = 0; }                    // $
    else if (c === 33) break;                                  // !
    else if ((c >= 65 && c <= 90) || (c >= 97 && c <= 122)) {  // o and other live states
      for (let k = 0; k < run; ++k) cell(x + k, y);
      x += run;
      if ((count += run) > 4_000_000) return false;
    }
  }
  return true;
}

export function drawThumbnail(canvas, entry, text, colors) {
  const size = canvas.width;
  const ctx = canvas.getContext('2d');
  ctx.fillStyle = colors.dead;
  ctx.fillRect(0, 0, size, size);
  const w = Math.max(1, entry.w), h = Math.max(1, entry.h);
  if (!text || w * h > 1 << 30) return false;
  const scale = Math.min((size - 4) / w, (size - 4) / h);
  const ox = (size - w * scale) / 2, oy = (size - h * scale) / 2;
  if (scale >= 1) {
    ctx.fillStyle = colors.alive;
    const s = Math.max(1, Math.floor(scale) - (scale >= 4 ? 1 : 0));
    return cells(text, (x, y) => ctx.fillRect(Math.floor(ox + x * scale), Math.floor(oy + y * scale), s, s));
  }
  // Smaller than a cell per pixel: density per pixel.
  const counts = new Float32Array(size * size);
  const ok = cells(text, (x, y) => { counts[Math.floor(oy + y * scale) * size + Math.floor(ox + x * scale)] += 1; });
  const image = ctx.getImageData(0, 0, size, size);
  const perPixel = 1 / (scale * scale);
  const parse = hex => [1, 3, 5].map(i => parseInt(hex.slice(i, i + 2), 16));
  const dead = parse(colors.dead), alive = parse(colors.alive);
  for (let i = 0; i < counts.length; ++i) {
    if (!counts[i]) continue;
    const k = 0.45 + 0.55 * Math.sqrt(Math.min(1, counts[i] / perPixel));
    for (let c = 0; c < 3; ++c) image.data[i * 4 + c] = dead[c] + (alive[c] - dead[c]) * k;
  }
  ctx.putImageData(image, 0, 0);
  return ok;
}

// ---- Panel ---------------------------------------------------------------------------------

function element(tag, className, attributes = {}) {
  const el = document.createElement(tag);
  if (className) el.className = className;
  for (const [key, value] of Object.entries(attributes)) el.setAttribute(key, value);
  return el;
}
function link(href, text) {
  const a = element('a', '', {href, target: '_blank', rel: 'noopener'});
  a.textContent = text;
  return a;
}

// Renders lexicon text: "## " headings, "• " list items, [[Title|label]] links.
function lexiconNodes(text, openPage) {
  const out = [];
  for (const paragraph of text.split('\n\n')) {
    if (paragraph.startsWith('## ')) {
      const h = element('h4');
      h.textContent = paragraph.slice(3);
      out.push(h);
      continue;
    }
    const lines = paragraph.split('\n');
    const list = lines.every(l => l.startsWith('• '));
    const block = element(list ? 'ul' : 'p');
    lines.forEach((line, i) => {
      const target = list ? element('li') : block;
      if (!list && i) target.append(document.createElement('br'));
      let rest = list ? line.slice(2) : line;
      for (;;) {
        const m = /\[\[([^|\]]+)\|([^\]]*)\]\]/.exec(rest);
        if (!m) { target.append(rest); break; }
        target.append(rest.slice(0, m.index));
        const a = element('a', '', {href: wikiUrl(m[1])});
        a.textContent = m[2];
        a.addEventListener('click', event => { event.preventDefault(); openPage(m[1]); });
        target.append(a);
        rest = rest.slice(m.index + m[0].length);
      }
      if (list) block.append(target);
    });
    out.push(block);
  }
  return out;
}

// actions: {load(text, entry), insert(text, entry), toast(text, options), close()}
export function createCatalogPanel(host, store, actions) {
  const panel = element('aside', 'catalog', {role: 'dialog', 'aria-modal': 'false'});
  panel.setAttribute('aria-label', t('catalog.title'));
  const header = element('header');
  const title = element('h2');
  title.textContent = t('catalog.title');
  const back = element('button', 'back', {type: 'button'});
  back.textContent = '‹';
  back.setAttribute('aria-label', t('catalog.back'));
  back.hidden = true;
  const close = element('button', 'close', {type: 'button'});
  close.textContent = '×';
  close.setAttribute('aria-label', t('dialog.close'));
  header.append(back, title, close);

  const filters = element('div', 'filters');
  const search = element('input', '', {type: 'search', autocomplete: 'off', spellcheck: 'false'});
  search.placeholder = t('catalog.search');
  search.setAttribute('aria-label', t('catalog.search'));
  const type = element('select');
  type.setAttribute('aria-label', t('catalog.type'));
  const period = element('select');
  period.setAttribute('aria-label', t('catalog.period'));
  const option = (select, value, label) => { const o = element('option', '', {value}); o.textContent = label; select.append(o); };
  option(type, '', t('catalog.allTypes'));
  for (const k of TYPES) option(type, k, t(`catalog.kind.${k}`));
  option(period, '', t('catalog.allPeriods'));
  for (const p of PERIODS) option(period, p.value, t('catalog.periodValue', {period: p.value}));
  filters.append(search, type, period);

  const status = element('div', 'status', {'aria-live': 'polite'});
  const list = element('ul', 'results', {role: 'list'});
  const detail = element('div', 'detail');
  detail.hidden = true;
  panel.append(header, filters, status, list, detail);

  let entries = [], shown = [], rendered = 0, colors = null, closed = false, byPage = new Map();
  const stack = [];  // detail history for the back button
  const thumbs = new IntersectionObserver(items => {
    for (const item of items) if (item.isIntersecting) { thumbs.unobserve(item.target); paintThumb(item.target); }
  }, {root: list, rootMargin: '200px'});

  function readColors() {
    const css = getComputedStyle(host);
    const hex = v => (/#[0-9a-f]{6}/i.exec(css.getPropertyValue(v)) || ['#000000'])[0];
    colors = {dead: hex('--cell-dead'), alive: hex('--cell-alive')};
  }
  async function paintThumb(canvas) {
    const entry = canvas.entry;
    try {
      const text = await store.pattern(entry);
      if (!closed) drawThumbnail(canvas, entry, text, colors);
    } catch { /* offline and not cached: stays blank */ }
  }
  function summary(e) {
    const parts = [t(`catalog.kind.${e.t}`)];
    if (e.p && e.t !== 'stilllife') parts.push(t('catalog.periodShort', {period: e.p}));
    if (e.v) parts.push(e.v);
    parts.push(`${formatInteger(e.w)}×${formatInteger(e.h)}`);
    return parts.join(' · ');
  }
  function thumbCanvas(entry, css) {
    const canvas = element('canvas', 'thumb');
    const dpr = Math.min(window.devicePixelRatio || 1, 2);
    canvas.width = canvas.height = Math.round(css * dpr);
    canvas.entry = entry;
    return canvas;
  }
  function item(e) {
    const li = element('li', '', {draggable: 'true', tabindex: '0'});
    const canvas = thumbCanvas(e, 48);
    const text = element('div', 'text');
    const name = element('div', 'name');
    name.textContent = e.n;
    const sub = element('div', 'sub');
    sub.textContent = summary(e);
    text.append(name, sub);
    li.append(canvas, text);
    li.addEventListener('click', () => showEntry(e));
    li.addEventListener('keydown', event => { if (event.key === 'Enter') showEntry(e); });
    // Drag onto the field: the app's drop handler pastes text/plain as a stamp.
    li.addEventListener('dragstart', event => {
      const rle = store.patternNow(e);
      if (!rle) { event.preventDefault(); return; }
      event.dataTransfer.setData('text/plain', rle);
      event.dataTransfer.effectAllowed = 'copy';
    });
    thumbs.observe(canvas);
    return li;
  }
  function renderMore() {
    const end = Math.min(shown.length, rendered + 80);
    const fragment = document.createDocumentFragment();
    for (; rendered < end; ++rendered) fragment.append(item(shown[rendered]));
    list.append(fragment);
  }
  function filter() {
    const words = fold(search.value).split(/\s+/).filter(Boolean);
    const kind = type.value, p = PERIODS.find(x => x.value === period.value);
    shown = entries.filter(e => (!kind || e.t === kind) && (!p || p.test(e.periodNumber)) && words.every(w => e.search.includes(w)));
    rendered = 0;
    list.replaceChildren();
    list.scrollTop = 0;
    if (!shown.length) {
      const empty = element('li', 'empty');
      empty.textContent = t('catalog.empty');
      list.append(empty);
    } else renderMore();
    updateStatus();
  }
  function updateStatus() {
    const pr = store.progress();
    const parts = [];
    if (entries.length) parts.push(t('catalog.count', {count: formatInteger(shown.length), total: formatInteger(entries.length)}));
    if (pr.state === 'downloading' && pr.total) parts.push(t('catalog.loading', {percent: Math.floor(100 * pr.done / pr.total)}));
    else if (pr.state === 'ready') parts.push(t('catalog.offline'));
    status.textContent = parts.join(' · ');
  }
  list.addEventListener('scroll', () => {
    if (list.scrollTop + list.clientHeight > list.scrollHeight - 400 && rendered < shown.length) renderMore();
  });

  // ---- Detail and lexicon ----
  function showDetail(build, push = true) {
    if (push) stack.push(build);
    list.hidden = filters.hidden = status.hidden = true;
    detail.hidden = false; back.hidden = false;
    detail.replaceChildren();
    detail.scrollTop = 0;
    build();
  }
  function showList() {
    stack.length = 0;
    list.hidden = filters.hidden = status.hidden = false;
    detail.hidden = true; back.hidden = true;
    title.textContent = t('catalog.title');
  }
  back.addEventListener('click', () => {
    stack.pop();
    const previous = stack[stack.length - 1];
    if (previous) showDetail(previous, false); else showList();
  });

  function field(dl, key, value) {
    if (!value) return;
    const dt = element('dt'), dd = element('dd');
    dt.textContent = t(key);
    if (value instanceof Node) dd.append(value); else dd.textContent = value;
    dl.append(dt, dd);
  }
  function showEntry(e) {
    showDetail(() => {
      title.textContent = e.n;
      const canvas = thumbCanvas(e, 160);
      canvas.classList.add('large');
      const buttons = element('div', 'buttons');
      const load = element('button', 'primary', {type: 'button'});
      load.textContent = t('catalog.load');
      const insert = element('button', '', {type: 'button'});
      insert.textContent = t('catalog.insert');
      buttons.append(load, insert);
      const dl = element('dl');
      field(dl, 'catalog.type', t(`catalog.kind.${e.t}`));
      if (e.t !== 'stilllife') field(dl, 'catalog.period', e.p);
      field(dl, 'catalog.speed', e.v);
      field(dl, 'catalog.size', `${formatInteger(e.w)} × ${formatInteger(e.h)}`);
      field(dl, 'catalog.cells', e.pop !== undefined ? formatInteger(e.pop) : '');
      field(dl, 'catalog.rule', e.r);
      field(dl, 'catalog.discovered', e.d ? (e.y ? t('catalog.discoveredBy', {name: e.d, year: e.y}) : e.d) : e.y);
      const comment = element('p', 'comment');
      comment.textContent = e.c || '';
      // Attribution: exactly what the pattern file says (plan 8, owner's decision).
      const rights = element('p', 'rights');
      rights.textContent = e.a ? t('catalog.copyright', {author: e.a}) : t('catalog.noAuthor');
      const source = element('p', 'rights');
      source.append(t('catalog.sourceArchive'), ' ', link(PATTERNS + e.f, e.f));
      detail.append(canvas, buttons, dl);
      if (e.c) detail.append(comment);
      detail.append(rights, source);
      const textPromise = store.pattern(e);
      textPromise.then(text => drawThumbnail(canvas, e, text, colors)).catch(() => {});
      const act = async kind => {
        try {
          const text = await textPromise;
          // Focus leaves the panel: Escape then cancels the stamp, not the panel.
          document.activeElement?.blur();
          if (kind === 'load') await actions.load(text, e); else await actions.insert(text, e);
          if (matchMedia('(pointer: coarse), (max-width: 640px)').matches) hide();
        } catch { actions.toast(t('catalog.unavailable'), {error: true}); }
      };
      load.addEventListener('click', () => act('load'));
      insert.addEventListener('click', () => act('insert'));
      if (e.k) lexiconSection(e.k, detail);
    });
  }
  async function lexiconSection(page, into) {
    const box = element('section', 'lexicon');
    into.append(box);
    try {
      const lexicon = await store.lexicon();
      const text = lexicon[page];
      if (!text) { box.remove(); return; }
      const h = element('h3');
      h.textContent = page;
      box.append(h, ...lexiconNodes(text, openPage), lexiconCredit(page));
    } catch { box.remove(); }
  }
  function lexiconCredit(page) {
    const p = element('p', 'rights');
    p.append(t('catalog.lexiconFrom'), ' ', link(wikiUrl(page), page), ', ',
      link(historyUrl(page), t('catalog.lexiconAuthors')), '. ', t('catalog.lexiconLicense'));
    return p;
  }
  function openPage(page) {
    showDetail(() => {
      title.textContent = page;
      const related = byPage.get(page) ?? [];
      if (related.length) {
        const ul = element('ul', 'related');
        for (const e of related.slice(0, 12)) {
          const li = element('li');
          const a = element('a', '', {href: '#'});
          a.textContent = e.n;
          a.addEventListener('click', event => { event.preventDefault(); showEntry(e); });
          li.append(a);
          ul.append(li);
        }
        const h = element('h4');
        h.textContent = t('catalog.patterns');
        detail.append(h, ul);
      }
      lexiconSection(page, detail);
    });
  }

  function hide() {
    if (closed) return;
    closed = true;
    thumbs.disconnect();
    unsubscribe();
    document.removeEventListener('keydown', key, true);
    panel.remove();
    actions.close?.();
  }
  const key = event => {
    if (event.key !== 'Escape' || !panel.contains(document.activeElement)) return;
    event.preventDefault(); event.stopPropagation();
    if (!detail.hidden) back.click(); else hide();
  };
  document.addEventListener('keydown', key, true);
  close.addEventListener('click', hide);
  search.addEventListener('input', filter);
  type.addEventListener('change', filter);
  period.addEventListener('change', filter);
  const unsubscribe = store.subscribe(updateStatus);

  host.append(panel);
  readColors();
  status.textContent = t('catalog.preparing');
  store.index().then(all => {
    if (closed) return;
    entries = all;
    byPage = new Map();
    for (const e of all) if (e.k) { if (!byPage.has(e.k)) byPage.set(e.k, []); byPage.get(e.k).push(e); }
    filter();
  }).catch(() => { status.textContent = t('catalog.unavailable'); });
  if (!matchMedia('(pointer: coarse)').matches) search.focus();
  return {close: hide, element: panel};
}
