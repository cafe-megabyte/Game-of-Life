// Offline package and updates (plan 5.3), adopted from Mandelbrot: the
// worker downloads the whole release, verifies every resource, then calls
// skipWaiting/clients.claim and reports offline-ready. It also injects the
// cross-origin isolation headers into every response it serves (plan 5.4),
// as a safety net for hosts that drop them.
const RELEASE = '__RELEASE__';
const BASE = new URL('./', self.location.href);
const PREFIX = `game-of-life-${BASE.pathname}-`;
const CACHE = `${PREFIX}${RELEASE}`;
const INVENTORY = new URL(`releases/${RELEASE}/offline-resources.json`, BASE).href;
const COMPLETE = new URL(`.offline-complete-${RELEASE}`, BASE).href;
const INDEX = new URL(`releases/${RELEASE}/index.html`, BASE).href;
const REQUIRED = __REQUIRED__;
const ALIASES = ['site.webmanifest', 'favicon.ico', 'apple-touch-icon.png'];
let repairPromise, verificationPromise;

function validateInventory(inventory) {
  if (inventory?.release !== RELEASE || !Array.isArray(inventory.resources)) throw new Error('Mixed offline release');
  const paths = new Set();
  for (const item of inventory.resources) {
    if (!item || typeof item.path !== 'string' || !Number.isSafeInteger(item.size) || item.size < 1 ||
        !item.path.startsWith(`releases/${RELEASE}/`) || !/^[a-zA-Z0-9./_-]+$/.test(item.path) || item.path.includes('..'))
      throw new Error('Invalid offline inventory');
    if (paths.has(item.path)) throw new Error('Duplicate offline resource');
    paths.add(item.path);
  }
  if (REQUIRED.some(name => !paths.has(`releases/${RELEASE}/${name}`))) throw new Error('Incomplete offline inventory');
  return inventory;
}

function complete() {
  if (!verificationPromise) {
    const pending = verify().finally(() => { if (verificationPromise === pending) verificationPromise = null; });
    verificationPromise = pending;
  }
  return verificationPromise;
}
async function verify() {
  try {
    const cache = await caches.open(CACHE);
    if (!await cache.match(COMPLETE)) return false;
    const response = await cache.match(INVENTORY);
    if (!response) return false;
    const inventory = validateInventory(await response.json());
    const valid = await Promise.all(inventory.resources.map(async item => {
      const response = await cache.match(new URL(item.path, BASE));
      return response?.ok && (await response.arrayBuffer()).byteLength === item.size;
    }));
    return valid.every(Boolean);
  } catch { return false; }
}

async function download() {
  const cache = await caches.open(CACHE);
  await cache.delete(COMPLETE);
  const response = await fetch(INVENTORY, {cache: 'no-store'});
  if (!response.ok) throw new Error('Missing offline inventory');
  const inventory = validateInventory(await response.clone().json());
  const results = await Promise.allSettled(inventory.resources.map(async item => {
    const url = new URL(item.path, BASE);
    const result = await fetch(url, {cache: 'no-store'});
    if (!result.ok) throw new Error(`Missing ${item.path}`);
    const bytes = await result.clone().arrayBuffer();
    if (bytes.byteLength !== item.size) throw new Error(`Incomplete ${item.path}`);
    if (url.href === INDEX && !new TextDecoder().decode(bytes).includes(`const DOCUMENT_RELEASE = '${RELEASE}'`))
      throw new Error('HTML belongs to another release');
    if (item.path.endsWith('.wasm') && new Uint8Array(bytes).slice(0, 4).join(',') !== '0,97,115,109')
      throw new Error('Invalid WASM resource');
    await cache.put(url, result);
  }));
  const failed = results.find(result => result.status === 'rejected');
  if (failed) throw failed.reason;
  await cache.put(INVENTORY, response);
  await cache.put(COMPLETE, new Response(RELEASE));
}

// Old releases stay until the new one is complete; then they are dropped.
async function dropOldCaches() {
  for (const name of await caches.keys()) if (name.startsWith(PREFIX) && name !== CACHE) await caches.delete(name);
}

self.addEventListener('install', event => event.waitUntil((async () => {
  try { await download(); await self.skipWaiting(); }
  catch (error) { await caches.delete(CACHE); throw error; }
})()));
self.addEventListener('activate', event => event.waitUntil((async () => {
  if (!await complete()) throw new Error('Incomplete offline package');
  await self.clients.claim();
  for (const client of await self.clients.matchAll()) client.postMessage({type: 'offline-ready', release: RELEASE});
  // Pages of the old release may still import its modules lazily; keep the
  // old caches for a while, then drop them.
  setTimeout(() => dropOldCaches().catch(() => {}), 10 * 60 * 1000);
})()));
self.addEventListener('message', event => {
  if (!['status', 'repair'].includes(event.data?.type) || !event.ports[0]) return;
  event.waitUntil((async () => {
    let ready = false;
    try { ready = repairPromise ? await repairPromise : await complete(); }
    catch (error) { console.debug('Game of Life offline verification:', error.message); }
    if (!ready && event.data.type === 'repair') {
      try {
        if (!repairPromise) repairPromise = (async () => {
          await download();
          verificationPromise = null;
          return complete();
        })().finally(() => { repairPromise = null; });
        ready = await repairPromise;
      } catch (error) { console.debug('Game of Life offline repair:', error.message); }
    }
    event.ports[0].postMessage({ready, release: RELEASE});
  })());
});

// Cross-origin isolation (plan 5.4): COOP/COEP/CORP on every response.
function isolated(response, url) {
  if (!response || response.status === 0 || response.type === 'opaque' || response.type === 'opaqueredirect') return response;
  const headers = new Headers(response.headers);
  headers.set('Cross-Origin-Opener-Policy', 'same-origin');
  headers.set('Cross-Origin-Embedder-Policy', 'require-corp');
  headers.set('Cross-Origin-Resource-Policy', 'same-origin');
  if (url && url.pathname.endsWith('.wasm')) headers.set('Content-Type', 'application/wasm');
  return new Response(response.body, {status: response.status, statusText: response.statusText, headers});
}

self.addEventListener('fetch', event => {
  const url = new URL(event.request.url);
  if (event.request.method !== 'GET' || url.origin !== BASE.origin || !url.pathname.startsWith(BASE.pathname)) return;
  event.respondWith((async () => {
    const cache = await caches.open(CACHE);
    if (event.request.mode === 'navigate') return isolated(await cache.match(INDEX) || await fetch(event.request), url);
    const alias = ALIASES.find(name => url.pathname === new URL(name, BASE).pathname);
    if (alias) {
      const response = await cache.match(new URL(`releases/${RELEASE}/${alias}`, BASE));
      if (response) return isolated(response, url);
      return isolated(await fetch(event.request), url);
    }
    const current = await cache.match(event.request, {ignoreSearch: true});
    if (current) return isolated(current, url);
    if (url.pathname.startsWith(new URL('releases/', BASE).pathname)) {
      for (const name of await caches.keys()) {
        if (!name.startsWith(PREFIX) || name === CACHE) continue;
        const old = await (await caches.open(name)).match(event.request, {ignoreSearch: true});
        if (old) return isolated(old, url);
      }
    }
    return isolated(await fetch(event.request), url);
  })());
});
