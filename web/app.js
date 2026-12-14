// The app (plan 10). The shell calls start(root, {restore, launchFiles}) and
// gets back {dispose, isIdle, snapshot, notifyUpdate} (plan 5.3).
//
// Workers: the coordinator owns the engine and the compute workers; the
// render worker owns the canvas and the GPU. This module is UI only and
// never blocks.
import {t, translate, formatInteger, formatNumber, formatPercent, formatCompact, formatDuration, errorText} from './i18n.js';
import {createView, fit, pan, rotateAt, zoomAt, rebase, screenToCell, cellToScreen, extractionRequest, MAX_ZOOM, defaultZoom} from './view.js';
import {createEngineClient} from './engine-client.js';
import {createInteraction} from './interaction.js';
import {createToasts, openDialog, openPalette, openMenu} from './ui.js';
import {ICONS} from './icons.js';
import {SAVE_FORMATS, pickFiles, readPatternFile, saveBytes, opfsWrite, opfsRead, PNG_KEYWORD} from './files.js';
import {encodeShare, decodeShare} from './share-url.js';
import {exportPng} from './png-export.js';
import {createVideoEncoder} from './mp4-export.js';
import {createCatalogStore, createCatalogPanel} from './catalog.js';

const SETTINGS_KEY = 'gol-settings';
const DEFAULTS = {theme: 'system', grid: true, pasteMode: 'or', tool: 'move', speed: 6, follow: false};
const RATES = [1, 2, 4, 8, 15, 30];
const MAX_SPEED = 66;
// Megacells: at most 2^6 meta generations per frame (MEGA_RUN_K in the coordinator).
const MEGA_MAX_SPEED = 36;
const IS_MAC = /Mac|iPhone|iPad/.test(navigator.platform || navigator.userAgent);
const MOD = IS_MAC ? '⌘' : 'Ctrl+';

function loadSettings() {
  try { return {...DEFAULTS, ...JSON.parse(localStorage.getItem(SETTINGS_KEY) || '{}')}; }
  catch { return {...DEFAULTS}; }
}

function hexColor(text, alpha = 1) {
  const m = /#([0-9a-f]{6})/i.exec(text);
  const v = m ? parseInt(m[1], 16) : 0;
  return [(v >> 16 & 255) / 255, (v >> 8 & 255) / 255, (v & 255) / 255, alpha];
}

// Generations per second: RATES, then 2^k per frame at about 60 frames a second.
function speedRate(index) { return index < 6 ? RATES[index] : 60 * 2 ** (index - 6); }
export function speedText(index) { return t('speed.rate', {value: formatCompact(speedRate(index))}); }
// With megacells: meta generations (2^24 generations each) per second, or
// the time one takes.
function megaSpeedText(index) {
  const rate = speedRate(index) / 2 ** 24;
  if (rate >= 0.95) return t('speed.meta', {value: formatNumber(rate, rate < 9.95 ? 1 : 0)});
  return t('speed.metaEvery', {time: formatDuration(1 / rate)});
}

// ---- DOM ---------------------------------------------------------------------------------

function button(name, labelKey, icon) {
  return `<button type="button" class="icon" data-action="${name}" data-i18n-label="${labelKey}" data-i18n-title="${labelKey}">${ICONS[icon]}</button>`;
}

// Must match the compact-layout media query in style.css.
const COMPACT_QUERY = '(pointer: coarse), (max-width: 640px)';

function template() {
  return `
  <div class="gol" tabindex="-1" data-tool="move">
    <canvas class="field"></canvas>
    <canvas class="overlay"></canvas>
    <nav class="toolbar" data-i18n-label="app.name">
      ${button('toggleRun', 'cmd.toggleRun', 'play')}
      ${button('stepBack', 'cmd.stepBack', 'stepBack')}
      ${button('step', 'cmd.step', 'step')}
      <label class="speed"><input type="range" min="0" max="${MAX_SPEED}" step="1" data-i18n-label="speed.label"><output></output></label>
      <span class="sep"></span>
      ${button('toolMove', 'cmd.toolMove', 'move')}
      ${button('toolDraw', 'cmd.toolDraw', 'draw')}
      ${button('toolSelect', 'cmd.toolSelect', 'select')}
      <span class="sep"></span>
      ${button('undo', 'cmd.undo', 'undo')}
      ${button('redo', 'cmd.redo', 'redo')}
      ${button('fit', 'cmd.fit', 'fit')}
      <span class="sep"></span>
      ${button('open', 'cmd.open', 'open')}
      ${button('save', 'cmd.save', 'save')}
      ${button('palette', 'cmd.palette', 'palette')}
      ${button('menu', 'menu.view', 'menu')}
    </nav>
    <div class="speed-bubble" hidden></div>
    <dl class="hud" aria-live="off">
      <dt data-i18n="hud.generation"></dt><dd data-hud="generation"></dd>
      <dt data-i18n="hud.population"></dt><dd data-hud="population"></dd>
      <dt data-i18n="hud.step"></dt><dd data-hud="step"></dd>
      <dt data-i18n="hud.rate"></dt><dd data-hud="rate"></dd>
      <dt data-i18n="hud.rule"></dt><dd data-hud="rule"></dd>
      <dt data-i18n="hud.megacells" data-mega hidden></dt><dd data-hud="megacells" data-mega hidden></dd>
      <dt data-i18n="hud.engine"></dt><dd data-hud="engine"></dd>
      <dt data-i18n="hud.memory"></dt><dd data-hud="memory"></dd>
      <dd class="limit" data-hud="limit"></dd>
    </dl>
    <canvas class="minimap" width="320" height="240" data-i18n-label="cmd.fit"></canvas>
    <button type="button" class="update" hidden data-i18n="toast.updateReady"></button>
  </div>`;
}

// ---- start --------------------------------------------------------------------------------

// A failed start releases its workers before the error reaches the shell.
export async function start(root, options = {}) {
  const cleanup = [];
  try { return await startApp(root, options, cleanup); }
  catch (error) { for (const f of cleanup) { try { f(); } catch { /* already gone */ } } throw error; }
}

// A hot swap keeps the document, and with it the old release's stylesheet;
// the new release brings its own before it renders.
async function useOwnStylesheet() {
  const href = new URL('style.css', import.meta.url).href;
  const links = [...document.querySelectorAll('link[rel="stylesheet"]')];
  if (links.some(link => link.href === href)) return;
  const link = document.createElement('link');
  link.rel = 'stylesheet'; link.href = href;
  await new Promise(resolve => { link.onload = link.onerror = resolve; document.head.append(link); });
  for (const old of links) if (/\/releases\/[^/]+\/style\.css$/.test(old.href)) old.remove();
}

async function startApp(root, {restore = null, launchFiles = [], release = ''} = {}, cleanup) {
  await useOwnStylesheet();
  root.innerHTML = template();
  const host = root.querySelector('.gol');
  translate(document);
  document.title = t('app.name');
  const field = host.querySelector('canvas.field'), overlay = host.querySelector('canvas.overlay');
  const minimap = host.querySelector('canvas.minimap');
  const toast = createToasts(host);
  const settings = loadSettings();
  const disposers = [];
  const listen = (target, type, fn, options) => { target.addEventListener(type, fn, options); disposers.push(() => target.removeEventListener(type, fn, options)); };
  let disposed = false, exporting = false, dialogOpen = 0, latest = null, clipboardInfo = null;
  let bounds = null, boundsTimer = 0, wasRunning = false;
  let catalogPanel = null;  // the open catalog panel (plan 8)
  // Megacells (plan 7): whether they run, whether a switch or a restore is
  // under way, and the scale of the cells (how often megafied) the view is for.
  let megaActive = false, megaBusy = false, restoring = false, viewScale = 0;

  function saveSettings() { try { localStorage.setItem(SETTINGS_KEY, JSON.stringify(settings)); } catch { /* private mode */ } }

  // ---- View ----
  const view = restore?.view ? {...createView(), ...restore.view, ax: BigInt(restore.view.ax), ay: BigInt(restore.view.ay)} : createView();
  function measure() {
    const r = host.getBoundingClientRect();
    view.width = Math.max(1, r.width); view.height = Math.max(1, r.height);
    view.dpr = Math.min(window.devicePixelRatio || 1, 3);
  }
  measure();

  // ---- Engine ----
  const coordinator = new Worker(new URL('coordinator-worker.js', import.meta.url), {type: 'module'});
  const engine = createEngineClient(coordinator);
  cleanup.push(() => engine.dispose());
  const coarse = matchMedia('(pointer: coarse)').matches;
  const deviceGiB = navigator.deviceMemory || 4;
  const budgetBytes = Math.max(256, Math.min(coarse ? 768 : 2048, deviceGiB * 1024 / 4)) * 1024 * 1024;
  const boot = await engine.call('boot', [{isolated: self.crossOriginIsolated === true, budgetBytes,
    hardwareConcurrency: navigator.hardwareConcurrency || 4}]);
  if (!boot.threaded) toast(t('toast.fallback'));

  // ---- Renderer ----
  const renderer = new Worker(new URL('render-worker.js', import.meta.url), {type: 'module'});
  cleanup.push(() => renderer.terminate(), () => { for (const d of disposers.splice(0)) d(); });
  const channel = new MessageChannel();
  const {viewCapacity} = await engine.call('connectRender', [channel.port1], [channel.port1]);
  const offscreen = field.transferControlToOffscreen();
  renderer.postMessage({type: 'init', canvas: offscreen, port: channel.port2, viewCapacity, memory: boot.memory,
    forceWebGL: new URLSearchParams(location.search).has('webgl')}, [offscreen, channel.port2]);
  let rendererName = '';
  renderer.onmessage = ({data}) => {
    if (data.event === 'renderer') { rendererName = data.backend; if (latest) renderState(latest); }
    else if (data.event === 'renderer-failed' || data.event === 'gpu-lost') toast(t('error.renderer', {message: data.message}), {error: true});
  };

  let viewQueued = false, interaction = null;
  function viewChanged() {
    if (viewQueued) return;
    viewQueued = true;
    requestAnimationFrame(() => {
      viewQueued = false;
      renderer.postMessage({type: 'view', view: {...view}});
      interaction.redraw();
      drawMinimap();
    });
  }

  function applyTheme() {
    if (settings.theme === 'system') delete document.documentElement.dataset.theme;
    else document.documentElement.dataset.theme = settings.theme;
    const css = getComputedStyle(document.documentElement);
    const v = name => css.getPropertyValue(name).trim();
    const gridAlpha = parseFloat(v('--grid-alpha')) || 0.5;
    renderer.postMessage({type: 'palette', palette: {dead: hexColor(v('--cell-dead')), alive: hexColor(v('--cell-alive')),
      grid: hexColor(v('--grid')), gridAlpha}});
    renderer.postMessage({type: 'grid', show: settings.grid});
    interaction?.setColors({selection: v('--selection'), edge: v('--selection-edge'), preview: v('--preview'), dead: v('--muted')});
    document.querySelector('meta[name="theme-color"]')?.setAttribute('content', v('--bg'));
    drawMinimap();
  }
  const scheme = matchMedia('(prefers-color-scheme: dark)');
  listen(scheme, 'change', () => applyTheme());

  // ---- Interaction ----
  interaction = createInteraction({
    host, overlay, view, changed: viewChanged,
    getTool: () => settings.tool,
    engine: {getCell: (x, y) => engine.call('getCell', [x, y])},
    onContextMenu: (x, y, cell) => contextMenu(x, y, cell),
    onEdit: (label, cells) => run(() => engine.call('setCells', [label, cells])),
    onPasteDone: (paste, at) => run(() => engine.call('paste', [at.x, at.y, paste.mode])),
  });
  disposers.push(() => interaction.dispose());
  applyTheme();
  viewChanged();

  // ---- Errors and state ----
  async function run(task) {
    try { return await task(); }
    catch (error) { if (!disposed) toast(errorText(error), {error: true}); return undefined; }
  }

  const hud = Object.fromEntries([...host.querySelectorAll('[data-hud]')].map(el => [el.dataset.hud, el]));
  const playButton = host.querySelector('[data-action="toggleRun"]');
  const speedInput = host.querySelector('.speed input'), speedOutput = host.querySelector('.speed output');
  const speedBubble = host.querySelector('.speed-bubble');
  const updateButton = host.querySelector('.update');

  function renderState(s) {
    latest = s;
    if ((!!s.mega !== megaActive || s.scale !== viewScale) && !megaBusy) megaChanged(s);
    interaction?.setGrid(s.grid);
    const m = s.mega;
    // With megacells the HUD shows the meta pattern; the megafied universe gets a line of its own.
    hud.generation.textContent = formatInteger(m ? m.tick : s.generation);
    hud.population.textContent = m ? (m.population === null ? '–' : formatInteger(m.population))
      : s.saturated ? t('hud.atLeast', {value: formatInteger(s.population)}) : formatInteger(s.population);
    for (const el of host.querySelectorAll('[data-mega]')) el.hidden = !m;
    hud.megacells.textContent = m ? t('megacell.hud', {generation: formatInteger(s.generation), cells: formatInteger(s.population)}) : '';
    hud.step.textContent = `2^${s.step}`;
    hud.rate.textContent = s.running ? formatNumber(s.rate, s.rate < 10 ? 1 : 0) : '–';
    hud.rule.textContent = s.rule;
    hud.engine.textContent = `${t('engine.' + s.engine)} · ${s.threaded && s.engine === 'hashlife' ? t('engine.threads', {count: s.workers}) : t('engine.single')}${rendererName ? ' · ' + rendererName : ''}`;
    hud.memory.textContent = formatPercent(s.memory);
    hud.limit.textContent = s.generation > s.g0 || s.g0 > 0n ? t('history.limit', {g0: formatInteger(s.g0)}) : '';
    // Only on a change: replacing the icon between press and release would swallow the click.
    if (playButton.dataset.running !== String(s.running)) {
      playButton.dataset.running = String(s.running);
      playButton.innerHTML = s.running ? ICONS.pause : ICONS.play;
      const label = t(s.running ? 'cmd.pause' : 'cmd.play');
      playButton.setAttribute('aria-label', label); playButton.title = label;
    }
    host.querySelector('[data-action="undo"]').disabled = !s.canUndo;
    host.querySelector('[data-action="redo"]').disabled = !s.canRedo;
    host.querySelector('[data-action="stepBack"]').disabled = s.generation <= s.g0;
    if (Number(speedInput.value) !== s.speed) speedInput.value = s.speed;
    sliderFill(); placeBubble();  // the engine may clamp the speed (megacells)
    showSpeed(speedOutput, s.speed);
    if (settings.follow && s.running) follow();
    scheduleBounds();
    if (!s.running && wasRunning) autosave();
    wasRunning = s.running;
  }
  engine.on(message => {
    if (message.event === 'state') renderState(message);
    else if (message.event === 'error') toast(errorText(message), {error: true});
  });

  // ---- Minimap (plan 10): pattern bounds and the visible area ----
  function scheduleBounds() {
    if (boundsTimer) return;
    boundsTimer = setTimeout(async () => {
      boundsTimer = 0;
      bounds = await engine.call('bounds').catch(() => null);
      drawMinimap();
    }, 400);
  }
  function minimapFrame() {
    const corners = [[0, 0], [view.width, 0], [view.width, view.height], [0, view.height]].map(([x, y]) => screenToCell(view, x, y));
    let x0 = corners[0].x, y0 = corners[0].y, x1 = x0, y1 = y0;
    for (const c of corners) { if (c.x < x0) x0 = c.x; if (c.x > x1) x1 = c.x; if (c.y < y0) y0 = c.y; if (c.y > y1) y1 = c.y; }
    if (bounds) {
      if (bounds.x0 < x0) x0 = bounds.x0; if (bounds.y0 < y0) y0 = bounds.y0;
      if (bounds.x1 > x1) x1 = bounds.x1; if (bounds.y1 > y1) y1 = bounds.y1;
    }
    const w = Number(x1 - x0 + 1n), h = Number(y1 - y0 + 1n);
    const k = Math.min((minimap.width - 16) / w, (minimap.height - 16) / h);
    const ox = (minimap.width - w * k) / 2, oy = (minimap.height - h * k) / 2;
    return {x0, y0, k, ox, oy, corners};
  }
  function drawMinimap() {
    if (!minimap.isConnected || getComputedStyle(minimap).display === 'none') return;
    const c = minimap.getContext('2d'), css = getComputedStyle(document.documentElement);
    const f = minimapFrame();
    const map = (x, y) => [f.ox + Number(x - f.x0) * f.k, f.oy + Number(y - f.y0) * f.k];
    c.clearRect(0, 0, minimap.width, minimap.height);
    if (bounds) {
      const [ax, ay] = map(bounds.x0, bounds.y0), [bx, by] = map(bounds.x1 + 1n, bounds.y1 + 1n);
      c.fillStyle = css.getPropertyValue('--cell-alive');
      c.globalAlpha = 0.6;
      c.fillRect(ax, ay, Math.max(2, bx - ax), Math.max(2, by - ay));
      c.globalAlpha = 1;
    }
    c.strokeStyle = css.getPropertyValue('--accent'); c.lineWidth = 2;
    c.beginPath();
    f.corners.forEach((p, i) => { const [x, y] = map(p.x, p.y); if (i) c.lineTo(x, y); else c.moveTo(x, y); });
    c.closePath(); c.stroke();
  }
  listen(minimap, 'click', event => {
    const r = minimap.getBoundingClientRect(), f = minimapFrame();
    const mx = (event.clientX - r.left) * minimap.width / r.width, my = (event.clientY - r.top) * minimap.height / r.height;
    const cx = f.x0 + BigInt(Math.floor((mx - f.ox) / f.k)), cy = f.y0 + BigInt(Math.floor((my - f.oy) / f.k));
    view.ax = cx; view.ay = cy; view.dx = 0; view.dy = 0;
    viewChanged();
  });

  // ---- Actions ----
  async function fitPattern() {
    const b = await engine.call('bounds');
    if (!b) { view.ax = 0n; view.ay = 0n; view.dx = 0; view.dy = 0; viewChanged(); return; }
    const angle = view.angle;
    // Beside the catalog's side panel, not under it.
    const covered = catalogPanel && !matchMedia(COMPACT_QUERY).matches ? catalogPanel.element.getBoundingClientRect().width + 16 : 0;
    const width = view.width;
    view.width = Math.max(1, width - covered);
    fit(view, b.x0, b.y0, b.x1, b.y1);
    view.width = width;
    view.angle = angle;
    if (covered) pan(view, -covered / 2, 0);
    viewChanged();
  }
  async function follow() {
    const b = await engine.call('bounds').catch(() => null);
    if (!b) return;
    const cx = (b.x0 + b.x1) / 2n, cy = (b.y0 + b.y1) / 2n;
    view.ax = cx; view.ay = cy; view.dx = 0.5; view.dy = 0.5;
    viewChanged();
  }
  function setTool(tool) {
    settings.tool = tool; saveSettings();
    host.dataset.tool = tool;
    for (const [action, name] of [['toolMove', 'move'], ['toolDraw', 'draw'], ['toolSelect', 'select']])
      host.querySelector(`[data-action="${action}"]`).setAttribute('aria-pressed', String(tool === name));
  }
  setTool(settings.tool);
  function setSpeed(value) {
    value = Math.max(0, Math.min(megaActive ? MEGA_MAX_SPEED : MAX_SPEED, value));
    settings.speed = value; saveSettings();
    return run(() => engine.call('setSpeed', [settings.speed]));
  }

  // ---- Megacells (plan 7) ----
  // Megacell (i, j) covers the cells from (32768 i, 32768 j) and stands for
  // cell (i, j); one meta generation is 2^24 generations. The lattice is
  // axis-aligned (the diamond drawing sits inside its square), so the meta
  // pattern keeps its orientation and switching only rescales the view.
  const MEGA_SHIFT = 15, MEGA_SIZE = 1n << 15n, MEGA_TICK_LOG2 = 24;
  // Cell coordinates <-> megafied coordinates, keeping the picture.
  function megaMapView(toMega) {
    if (toMega) {
      view.ax *= MEGA_SIZE; view.ay *= MEGA_SIZE;
      view.dx *= Number(MEGA_SIZE); view.dy *= Number(MEGA_SIZE);
      view.zoom -= MEGA_SHIFT;
    } else {
      const down = (a, d) => {
        let q = a / MEGA_SIZE, r = a % MEGA_SIZE;
        if (r < 0n) { q -= 1n; r += MEGA_SIZE; }
        return [q, (Number(r) + d) / Number(MEGA_SIZE)];
      };
      [view.ax, view.dx] = down(view.ax, view.dx);
      [view.ay, view.dy] = down(view.ay, view.dy);
      view.zoom = Math.min(MAX_ZOOM, view.zoom + MEGA_SHIFT);
    }
    rebase(view);
    viewChanged();
  }
  // Switching keeps the picture and multiplies the speed by 2^24 (one meta
  // generation per megatick), so the megacells react as fast as the cells did.
  function megaSpeedShift(on) {
    const value = settings.speed + (on ? MEGA_TICK_LOG2 : -MEGA_TICK_LOG2);
    settings.speed = Math.max(0, Math.min(on ? MEGA_MAX_SPEED : MAX_SPEED, value)); saveSettings();
    engine.call('setSpeed', [settings.speed]).catch(() => {});
  }
  // Follows the engine when megacells came or went or the scale of the cells
  // changed (a command, undo, redo, load, restore). View and speed follow the
  // scale: dissolved megacells keep theirs. A restored view already fits.
  function megaChanged(s) {
    megaActive = !!s.mega;
    interaction.selection = null;
    if (restoring) viewScale = s.scale;
    for (; viewScale < s.scale; ++viewScale) { megaMapView(true); megaSpeedShift(true); }
    for (; viewScale > s.scale; --viewScale) { megaMapView(false); megaSpeedShift(false); }
    if (megaActive && settings.speed > MEGA_MAX_SPEED) setSpeed(MEGA_MAX_SPEED);
  }
  async function switchMegacells(method, message) {
    if (megaBusy) return;
    megaBusy = true;
    try {
      const wasRunning = !!latest?.running;
      const s = await run(() => engine.call(method));
      if (!s) return;
      megaChanged(s);
      toast(t(message));
      if (wasRunning) engine.call('play').catch(() => {});
    } finally { megaBusy = false; }
  }
  function toggleMegacells() {
    return megaActive ? switchMegacells('megaOff', 'megacell.off') : switchMegacells('megaOn', 'megacell.active');
  }
  async function copySelection(cut = false) {
    const s = interaction.selection;
    if (!s) return;
    clipboardInfo = await run(() => engine.call(cut ? 'cut' : 'copy', [s]));
    if (!clipboardInfo) return;
    // System clipboard as RLE; Safari accepts a promise inside ClipboardItem.
    const text = engine.call('clipboardText');
    try {
      if (window.ClipboardItem && navigator.clipboard?.write)
        await navigator.clipboard.write([new ClipboardItem({'text/plain': text.then(s => new Blob([s], {type: 'text/plain'}))})]);
      else await navigator.clipboard?.writeText(await text);
    } catch { /* the internal clipboard still works */ }
    toast(t('toast.copied'));
  }
  async function pasteText(text) {
    if (text && /[bo$!.*O]|^#/m.test(text)) {
      const info = await run(() => engine.call('clipboardFromBytes', [new TextEncoder().encode(text)]));
      if (info) { clipboardInfo = info; interaction.startPaste(info, settings.pasteMode); return; }
    }
    if (clipboardInfo) interaction.startPaste(clipboardInfo, settings.pasteMode);
  }
  async function pasteCommand() {
    let text = '';
    try { text = await navigator.clipboard?.readText?.() ?? ''; } catch { /* permission denied: internal clipboard */ }
    await pasteText(text);
  }
  async function transform(op) {
    const s = interaction.selection;
    if (!s) return;
    const r = await run(() => engine.call('transform', [s, op]));
    if (r) interaction.selection = r;
  }
  async function randomFill() {
    const s = interaction.selection;
    if (!s) return;
    await run(() => engine.call('randomFill', [s, 0.5, `${Date.now()}`, 'C1']));
  }
  async function selectAll() {
    const b = await engine.call('bounds');
    interaction.selection = b ? {x0: b.x0, y0: b.y0, x1: b.x1, y1: b.y1} : null;
  }

  // ---- Dialogs ----
  async function dialog(options) {
    ++dialogOpen;
    try { return await openDialog(host, options); } finally { --dialogOpen; }
  }
  async function gotoDialog() {
    const s = latest;
    const values = await dialog({titleKey: 'goto.title', fields: [{name: 'gen', labelKey: 'goto.label', type: 'number', value: String(s?.generation ?? 0n)}],
      validate: ({gen}) => {
        if (!/^\s*\d+\s*$/.test(gen)) return t('goto.invalid');
        if (BigInt(gen.trim()) < (latest?.g0 ?? 0n)) return t('goto.before', {g0: formatInteger(latest.g0)});
        return null;
      }});
    if (values) await run(() => engine.call('goto', [BigInt(values.gen.trim())]));
  }
  async function ruleDialog() {
    if (megaActive) { toast(t('rule.locked')); return; }
    const values = await dialog({titleKey: 'rule.title', fields: [{name: 'rule', labelKey: 'rule.label', value: latest?.rule ?? 'B3/S23'}],
      validate: async ({rule}) => {
        const status = await engine.call('checkRule', [rule.trim()]);
        return status ? errorText({code: 13, detail: status}) : null;
      }});
    if (!values) return;
    // A rule without a grid suffix keeps the current grid; the shape dialog changes it.
    let rule = values.rule.trim();
    const suffix = (latest?.rule ?? '').split(':')[1];
    if (suffix && !rule.includes(':') && !(await engine.call('checkRule', [`${rule}:${suffix}`]))) rule = `${rule}:${suffix}`;
    await run(() => engine.call('setRule', [rule]));
  }
  // Torus and bounded plane (plan 6.3) are Golly rule suffixes (":T80,60",
  // ":P80,60"); this dialog edits the suffix of the current rule.
  async function topologyDialog() {
    if (megaActive) { toast(t('rule.locked')); return; }
    const [base, suffix = ''] = (latest?.rule ?? 'B3/S23').split(':');
    const m = /^([TP])(\d+),(\d+)$/i.exec(suffix);
    const kind = m ? (m[1].toUpperCase() === 'T' ? 'torus' : 'plane') : 'infinite';
    const values = await dialog({titleKey: 'topology.title', fields: [
      {name: 'kind', labelKey: 'topology.kind', type: 'select', value: kind,
        options: ['infinite', 'torus', 'plane'].map(k => ({value: k, label: t(`topology.${k}`)}))},
      {name: 'width', labelKey: 'topology.width', type: 'number', value: m ? m[2] : '256'},
      {name: 'height', labelKey: 'topology.height', type: 'number', value: m ? m[3] : '256'},
    ], validate: ({kind, width, height}) => {
      if (kind === 'infinite') return null;
      const ok = n => Number.isInteger(Number(n)) && Number(n) >= 1 && Number(n) <= 4096;
      return ok(width) && ok(height) ? null : t('topology.invalid');
    }});
    if (!values) return;
    const rule = values.kind === 'infinite' ? base
      : `${base}:${values.kind === 'torus' ? 'T' : 'P'}${Number(values.width)},${Number(values.height)}`;
    if (!await run(() => engine.call('setRule', [rule]))) return;
    if (values.kind !== 'infinite') {
      const w = BigInt(values.width), h = BigInt(values.height);
      const x0 = -(w / 2n), y0 = -(h / 2n);
      const angle = view.angle;
      fit(view, x0, y0, x0 + w - 1n, y0 + h - 1n);
      view.angle = angle;
      viewChanged();
    }
  }
  async function soupDialog() {
    const symmetries = ['C1', 'C2', 'C4', 'D2', 'D4', 'D8'];
    const values = await dialog({titleKey: 'soup.title', fields: [
      {name: 'seed', labelKey: 'soup.seed', value: Math.random().toString(36).slice(2, 10)},
      {name: 'size', labelKey: 'soup.size', type: 'number', value: '64'},
      {name: 'density', labelKey: 'soup.density', type: 'number', value: '50'},
      {name: 'symmetry', labelKey: 'soup.symmetry', type: 'select', value: 'C1', options: symmetries.map(s => ({value: s, label: t(`soup.sym.${s}`)}))},
    ], validate: ({size, density}) => {
      const n = Number(size), d = Number(density);
      if (!Number.isInteger(n) || n < 1 || n > 65536 || !(d >= 0 && d <= 100)) return t('soup.invalid');
      return null;
    }});
    if (!values) return;
    await run(() => engine.call('soup', [{size: Number(values.size), density: Number(values.density) / 100, seed: values.seed, symmetry: values.symmetry}]));
    await fitPattern();
  }
  async function saveDialog() {
    const big = (latest?.population ?? 0n) > 300000n;
    const options = Object.entries(SAVE_FORMATS).map(([value, f]) => ({value, label: t(f.labelKey)}));
    options.push({value: 'png', label: t('format.png')});
    const values = await dialog({titleKey: 'save.title', fields: [
      {name: 'name', labelKey: 'save.name', value: 'pattern'},
      {name: 'format', labelKey: 'save.format', type: 'select', value: big ? 'mc' : 'rle', options},
    ]});
    if (!values) return;
    exporting = true;
    try {
      let bytes;
      if (values.format === 'png') bytes = await pngBytes();
      else bytes = await engine.call('save', [values.format]);
      if (!bytes) return;
      const name = await saveBytes(bytes, values.name || 'pattern', values.format);
      if (name) toast(t('toast.saved', {name}));
    } catch (error) { toast(errorText(error), {error: true}); }
    finally { exporting = false; }
  }
  async function pngBytes() {
    const b = await engine.call('bounds');
    if (!b) { toast(t('analysis.empty')); return null; }
    const info = await engine.call('copy', [b]);
    if (!info?.cells) { toast(t('error.tooLarge'), {error: true}); return null; }
    clipboardInfo = info;
    const text = await engine.call('clipboardText');
    const css = getComputedStyle(document.documentElement);
    return exportPng(info, text, {dead: css.getPropertyValue('--cell-dead').trim(), alive: css.getPropertyValue('--cell-alive').trim(), keyword: PNG_KEYWORD});
  }
  // ---- Video export (plan 9.6): the current view, frame by frame ----
  async function videoDialog() {
    const values = await dialog({titleKey: 'video.title', fields: [
      {name: 'frames', labelKey: 'video.frames', type: 'number', value: '300'},
      {name: 'step', labelKey: 'video.step', type: 'number', value: String(latest?.step ?? 0)},
      {name: 'fps', labelKey: 'video.fps', type: 'number', value: '30'},
    ], validate: ({frames, step, fps}) => {
      const int = (v, lo, hi) => Number.isInteger(Number(v)) && Number(v) >= lo && Number(v) <= hi;
      return int(frames, 1, 36000) && int(step, 0, 60) && int(fps, 1, 60) ? null : t('video.invalid');
    }});
    if (values) await exportVideo(Number(values.frames), Number(values.step), Number(values.fps));
  }

  async function exportVideo(frames, step, fps) {
    await engine.call('pause');
    // Video pixels per CSS pixel: the device resolution, at most 1920 x 1080.
    const factor = Math.min(view.dpr, 1920 / view.width, 1080 / view.height);
    const width = Math.max(16, Math.round(view.width * factor / 2) * 2), height = Math.max(16, Math.round(view.height * factor / 2) * 2);
    const video = await createVideoEncoder({width, height, fps});
    if (!video) { toast(t('video.unsupported'), {error: true}); return; }
    const shot = {...view, dpr: factor};
    const css = getComputedStyle(host);
    const dead = hexColor(css.getPropertyValue('--cell-dead')), alive = hexColor(css.getPropertyValue('--cell-alive'));
    // Sample value -> colour, as in the renderer: density with a visible floor.
    const lut = new Uint32Array(256);
    const canvas = new OffscreenCanvas(width, height), ctx = canvas.getContext('2d');
    let cancelled = false;
    const onKey = event => { if (event.key === 'Escape') { cancelled = true; event.stopPropagation(); } };
    document.addEventListener('keydown', onKey, true);
    const progress = toast(t('video.progress', {frame: 0, total: frames}), {duration: Infinity});
    exporting = true; ++dialogOpen;
    try {
      let generation = latest?.generation ?? 0n;
      for (let i = 0; i < frames && !cancelled; ++i) {
        const r = await engine.call('samples', [extractionRequest(shot, viewCapacity, 0)]);
        const dense = r.z > 0;
        for (let v = 0; v < 256; ++v) {
          const k = v === 0 ? 0 : dense ? 0.45 + 0.55 * Math.sqrt(v / 255) : 1;
          const mix = c => Math.round(255 * (dead[c] + (alive[c] - dead[c]) * k));
          lut[v] = (255 << 24) | (mix(2) << 16) | (mix(1) << 8) | mix(0);
        }
        const image = new ImageData(r.width, r.height);
        const pixels = new Uint32Array(image.data.buffer);
        for (let j = 0; j < r.bytes.length; ++j) pixels[j] = lut[r.bytes[j]];
        const tile = new OffscreenCanvas(r.width, r.height);
        tile.getContext('2d').putImageData(image, 0, 0);
        ctx.setTransform(1, 0, 0, 1, 0, 0);
        ctx.fillStyle = `rgb(${dead[0] * 255},${dead[1] * 255},${dead[2] * 255})`;
        ctx.fillRect(0, 0, width, height);
        const zb = BigInt(r.z), origin = cellToScreen(shot, r.sx0 << zb, r.sy0 << zb);
        const k = 2 ** (r.z + shot.zoom) * factor, c = Math.cos(shot.angle) * k, sn = Math.sin(shot.angle) * k;
        ctx.setTransform(c, sn, -sn, c, origin.x * factor, origin.y * factor);
        ctx.imageSmoothingEnabled = false;
        ctx.drawImage(tile, 0, 0);
        await video.add(canvas);
        progress.update(t('video.progress', {frame: i + 1, total: frames}));
        if (i + 1 < frames) generation = await engine.call('goto', [generation + (1n << BigInt(step))]);
      }
      if (cancelled) { video.cancel(); toast(t('video.cancelled')); return; }
      const bytes = await video.finish();
      const name = await saveBytes(bytes, 'life', 'mp4');
      if (name) toast(t('toast.saved', {name}));
    } catch (error) {
      video.cancel();
      toast(errorText(error), {error: true});
    } finally {
      progress.close();
      document.removeEventListener('keydown', onKey, true);
      exporting = false; --dialogOpen;
    }
  }

  // ---- Catalog (plan 8) ----
  // The catalog downloads in the background once the app runs (it is
  // offline-ready by then); the panel works before that from the network.
  const catalog = createCatalogStore(new URL('../../catalog/', import.meta.url));
  const catalogTimer = setTimeout(() => {
    catalog.download().then(first => { if (first && !disposed) toast(t('catalog.ready')); }).catch(() => {});
  }, 3000);
  disposers.push(() => { clearTimeout(catalogTimer); catalogPanel?.close(); });
  function toggleCatalog() {
    if (catalogPanel) { catalogPanel.close(); return; }
    catalogPanel = createCatalogPanel(host, catalog, {
      toast,
      close: () => { catalogPanel = null; },
      load: async (text, entry) => {
        const result = await run(() => engine.call('load', [new TextEncoder().encode(text), 'auto']));
        if (!result) return;
        interaction.selection = null;
        await fitPattern();
        toast(t('toast.loaded', {name: entry.n}));
      },
      insert: text => pasteText(text),
    });
    catalog.download().catch(() => {});
  }

  async function aboutDialog() {
    const body = document.createElement('div');
    const p = (text) => { const el = document.createElement('p'); el.textContent = text; body.append(el); return el; };
    const h = (text) => { const el = document.createElement('h3'); el.textContent = text; body.append(el); };
    p(t('about.text'));
    p(t('about.version', {release: release || '–'}));
    p(t('about.mit'));
    h(t('about.sources'));
    p(t('about.archive'));
    p(t('about.megacell'));
    p(t('about.lexicon'));
    p(t('about.gfdl'));
    h(t('about.licenses'));
    for (const file of ['LICENSE.txt', 'XCC-LICENSE.txt', 'GFDL-1.2.txt']) {
      const pre = document.createElement('pre');
      pre.setAttribute('lang', 'en');
      body.append(pre);
      fetch(new URL(file, import.meta.url)).then(r => r.ok ? r.text() : '').then(text => { pre.textContent = text; }).catch(() => {});
    }
    await dialog({titleKey: 'about.title', body, okKey: 'dialog.close', cancel: false});
  }
  async function analyze() {
    const result = await run(() => engine.call('analyze', [4096]));
    if (!result) return;
    const text = result.kind === 'empty' ? t('analysis.empty')
      : result.kind === 'still' ? t('analysis.still')
      : result.kind === 'oscillator' ? t('analysis.oscillator', {period: result.period})
      : result.kind === 'spaceship' ? t('analysis.spaceship', {period: result.period, dx: String(result.dx), dy: String(result.dy),
          speed: speedFraction(result)})
      : t('analysis.none', {limit: formatInteger(result.limit)});
    toast(text, {duration: 6000});
  }
  function speedFraction({period, dx, dy}) {
    const d = Number(dx < 0n ? -dx : dx) > Number(dy < 0n ? -dy : dy) ? (dx < 0n ? -dx : dx) : (dy < 0n ? -dy : dy);
    const gcd = (a, b) => b ? gcd(b, a % b) : a;
    const g = gcd(Number(d), period);
    return `${Number(d) / g === 1 ? '' : Number(d) / g}c/${period / g}`;
  }
  async function graphDialog() {
    const canvas = document.createElement('canvas');
    canvas.width = 400; canvas.height = 160; canvas.style.width = '100%';
    const c = canvas.getContext('2d'), css = getComputedStyle(document.documentElement);
    const data = populationLog.slice(-400);
    const max = data.reduce((m, v) => v > m ? v : m, 1);
    c.strokeStyle = css.getPropertyValue('--accent'); c.lineWidth = 2; c.beginPath();
    data.forEach((v, i) => { const x = i * canvas.width / Math.max(1, data.length - 1), y = canvas.height - 4 - (canvas.height - 8) * v / max; if (i) c.lineTo(x, y); else c.moveTo(x, y); });
    c.stroke();
    await dialog({titleKey: 'cmd.graph', body: canvas, okKey: 'dialog.close', cancel: false});
  }
  const populationLog = [];
  engine.on(m => { if (m.event === 'state') { populationLog.push(Number(m.population)); if (populationLog.length > 2000) populationLog.splice(0, 1000); } });

  // ---- Files ----
  async function loadPattern(file) {
    const pattern = await readPatternFile(file).catch(() => null);
    if (!pattern) { toast(t('error.noFile'), {error: true}); return false; }
    const result = await run(() => engine.call('load', [pattern.bytes, 'auto']));
    if (!result) return false;
    interaction.selection = null;
    await fitPattern();
    toast(t('toast.loaded', {name: pattern.name || '–'}));
    return true;
  }
  async function openFiles() {
    const files = await pickFiles();
    if (files[0]) await loadPattern(files[0]);
  }
  listen(host, 'dragover', event => { event.preventDefault(); host.classList.add('drop-target'); });
  listen(host, 'dragleave', () => host.classList.remove('drop-target'));
  listen(host, 'drop', async event => {
    event.preventDefault();
    host.classList.remove('drop-target');
    const file = event.dataTransfer.files[0];
    if (file) await loadPattern(file);
    else {
      const text = event.dataTransfer.getData('text/plain');
      if (text) await pasteText(text);
    }
  });
  listen(document, 'paste', event => {
    if (event.target.closest?.('input, textarea')) return;
    event.preventDefault();
    pasteText(event.clipboardData?.getData('text/plain') ?? '');
  });

  // ---- Autosave (plan 9.2) ----
  let autosaving = false;
  async function autosave() {
    if (autosaving || disposed) return;
    autosaving = true;
    try {
      const snap = await engine.call('snapshot');
      await opfsWrite('autosave.mc', snap.mc);
      await opfsWrite('autosave.json', new TextEncoder().encode(JSON.stringify({generation: String(snap.generation), mega: snap.mega, region: snap.region, scale: snap.scale, view: plainView()})));
    } catch { /* storage unavailable or full */ }
    finally { autosaving = false; }
  }
  function plainView() { return {...view, ax: String(view.ax), ay: String(view.ay)}; }
  const autosaveTimer = setInterval(() => { if (latest?.running) autosave(); }, 30000);
  disposers.push(() => clearInterval(autosaveTimer));
  listen(document, 'visibilitychange', () => { if (document.hidden) autosave(); });

  // A snapshot with megacells holds the meta pattern, its rule and the block
  // around it (missing in older ones, like the scale); the view is already
  // the megafied one.
  async function restoreState(state) {
    const scale = state.scale ?? (state.mega ? 1 : 0);
    restoring = true;
    try {
      await engine.call('load', [state.mc, 'mc']);
      if (state.mega) await engine.call('setRule', [state.mega]);
      await engine.call('setGeneration', [BigInt(state.generation), state.mega ? scale - 1 : scale]);
      if (state.mega) await engine.call('megaOn', [{fresh: true, region: state.region ?? null}]);
      megaChanged(await engine.call('state'));
    } finally { restoring = false; }
  }

  // ---- Commands (plan 9.1): one registry for keys, palette and menus ----
  const hasSelection = () => !!interaction.selection;
  const commands = [
    // What the button shows: a second press while the engine is busy cannot undo the first.
    {id: 'toggleRun', key: 'cmd.toggleRun', shortcut: t('key.space'), run: () => run(() => engine.call(latest?.running ? 'pause' : 'play'))},
    {id: 'step', key: 'cmd.step', shortcut: 'N', run: () => run(() => engine.call('stepOnce'))},
    {id: 'stepBack', key: 'cmd.stepBack', shortcut: 'B', enabled: () => latest && latest.generation > latest.g0, run: () => run(() => engine.call('stepBack'))},
    {id: 'rewind', key: 'cmd.rewind', enabled: () => latest && latest.generation > latest.g0, run: () => run(() => engine.call('goto', [latest.g0]))},
    {id: 'faster', key: 'cmd.faster', shortcut: '+', run: () => setSpeed(settings.speed + 1)},
    {id: 'slower', key: 'cmd.slower', shortcut: '−', run: () => setSpeed(settings.speed - 1)},
    {id: 'fit', key: 'cmd.fit', shortcut: 'F', run: fitPattern},
    {id: 'goto', key: 'cmd.goto', shortcut: 'G', run: gotoDialog},
    {id: 'toolMove', key: 'cmd.toolMove', shortcut: '1', run: () => setTool('move')},
    {id: 'toolDraw', key: 'cmd.toolDraw', shortcut: '2', run: () => setTool('draw')},
    {id: 'toolSelect', key: 'cmd.toolSelect', shortcut: '3', run: () => setTool('select')},
    {id: 'toolLine', key: 'cmd.toolLine', shortcut: '4', run: () => setTool('line')},
    {id: 'toolRect', key: 'cmd.toolRect', shortcut: '5', run: () => setTool('rect')},
    {id: 'palette', key: 'cmd.palette', shortcut: `${MOD}K`, run: () => palette()},
    {id: 'undo', key: 'cmd.undo', shortcut: `${MOD}Z`, enabled: () => latest?.canUndo, run: async () => {
      const label = await run(() => engine.call('undo'));
      if (label) toast(t('toast.undo', {what: t(`undo.${label}`)}));
    }},
    {id: 'redo', key: 'cmd.redo', shortcut: `⇧${MOD}Z`, enabled: () => latest?.canRedo, run: async () => {
      const label = await run(() => engine.call('redo'));
      if (label) toast(t('toast.redo', {what: t(`undo.${label}`)}));
    }},
    {id: 'copy', key: 'cmd.copy', shortcut: `${MOD}C`, enabled: hasSelection, run: () => copySelection(false)},
    {id: 'cut', key: 'cmd.cut', shortcut: `${MOD}X`, enabled: hasSelection, run: () => copySelection(true)},
    {id: 'paste', key: 'cmd.paste', shortcut: `${MOD}V`, run: pasteCommand},
    {id: 'pasteMode', key: 'cmd.pasteMode', run: () => {
      const modes = ['or', 'copy', 'xor'];
      settings.pasteMode = modes[(modes.indexOf(settings.pasteMode) + 1) % 3]; saveSettings();
      toast(t(`paste.${settings.pasteMode}`));
    }},
    {id: 'clearSelection', key: 'cmd.clearSelection', shortcut: t('key.delete'), enabled: hasSelection, run: () => run(() => engine.call('clearRect', [interaction.selection, true]))},
    {id: 'clearOutside', key: 'cmd.clearOutside', enabled: hasSelection, run: () => run(() => engine.call('clearRect', [interaction.selection, false]))},
    {id: 'selectAll', key: 'cmd.selectAll', shortcut: `${MOD}A`, run: selectAll},
    {id: 'deselect', key: 'cmd.deselect', enabled: hasSelection, run: () => { interaction.selection = null; }},
    {id: 'randomFill', key: 'cmd.randomFill', enabled: hasSelection, run: randomFill},
    {id: 'rotateCw', key: 'cmd.rotateCw', shortcut: '>', enabled: hasSelection, run: () => transform('cw')},
    {id: 'rotateCcw', key: 'cmd.rotateCcw', shortcut: '<', enabled: hasSelection, run: () => transform('ccw')},
    {id: 'flipH', key: 'cmd.flipH', enabled: hasSelection, run: () => transform('flipH')},
    {id: 'flipV', key: 'cmd.flipV', enabled: hasSelection, run: () => transform('flipV')},
    {id: 'clearAll', key: 'cmd.clearAll', run: async () => {
      const body = document.createElement('p');
      body.textContent = t('clear.confirm');
      if (!await dialog({titleKey: 'clear.title', body, okKey: 'clear.ok'})) return;
      // Also when the universe was empty already; not after an error.
      if (!await run(async () => { await engine.call('clear'); return true; })) return;
      // A fresh start: megacells off, and the view back to the origin, unrotated,
      // at a zoom that shows the grid lines.
      megaChanged(await engine.call('state'));
      const {ax, ay, dx, dy, angle} = createView();
      Object.assign(view, {ax, ay, dx, dy, zoom: defaultZoom(view.dpr), angle});
      viewChanged();
    }},
    {id: 'open', key: 'cmd.open', shortcut: `${MOD}O`, run: openFiles},
    {id: 'save', key: 'cmd.save', shortcut: `${MOD}S`, run: saveDialog},
    {id: 'rule', key: 'cmd.rule', run: ruleDialog},
    {id: 'topology', key: 'cmd.topology', run: topologyDialog},
    {id: 'soup', key: 'cmd.soup', run: soupDialog},
    {id: 'megacells', key: 'cmd.megacells', shortcut: 'M', checked: () => megaActive, run: toggleMegacells},
    {id: 'dissolve', key: 'cmd.dissolve', enabled: () => megaActive, run: () => switchMegacells('megaDissolve', 'megacell.dissolved')},
    {id: 'catalog', key: 'cmd.catalog', shortcut: 'P', checked: () => !!catalogPanel, run: toggleCatalog},
    ...['system', 'light', 'dark'].map(theme => ({id: `theme-${theme}`, key: `cmd.theme.${theme}`, checked: () => settings.theme === theme,
      run: () => { settings.theme = theme; saveSettings(); applyTheme(); }})),
    {id: 'grid', key: 'cmd.grid', checked: () => !!settings.grid, run: () => { settings.grid = !settings.grid; saveSettings(); applyTheme(); }},
    {id: 'rotateView', key: 'cmd.rotateView', run: () => { rotateAt(view, Math.PI / 4, view.width / 2, view.height / 2); viewChanged(); }},
    {id: 'resetRotation', key: 'cmd.resetRotation', enabled: () => view.angle !== 0, run: () => { rotateAt(view, -view.angle, view.width / 2, view.height / 2); view.angle = 0; viewChanged(); }},
    {id: 'fullscreen', key: 'cmd.fullscreen', checked: () => !!document.fullscreenElement, enabled: () => !!document.documentElement.requestFullscreen, run: () => {
      if (document.fullscreenElement) document.exitFullscreen(); else document.documentElement.requestFullscreen().catch(() => {});
    }},
    {id: 'analyze', key: 'cmd.analyze', run: analyze},
    {id: 'graph', key: 'cmd.graph', run: graphDialog},
    {id: 'follow', key: 'cmd.follow', checked: () => !!settings.follow, run: () => { settings.follow = !settings.follow; saveSettings(); if (settings.follow) follow(); }},
    {id: 'share', key: 'cmd.share', run: share},
    {id: 'exportPng', key: 'cmd.exportPng', run: async () => {
      exporting = true;
      try { const bytes = await pngBytes(); if (bytes) { const name = await saveBytes(bytes, 'pattern', 'png'); if (name) toast(t('toast.saved', {name})); } }
      catch (error) { toast(errorText(error), {error: true}); }
      finally { exporting = false; }
    }},
    {id: 'exportVideo', key: 'cmd.exportVideo', enabled: () => !!globalThis.VideoEncoder, run: videoDialog},
    {id: 'about', key: 'cmd.about', run: aboutDialog},
  ].map(c => ({...c, label: t(c.key), enabled: c.enabled ?? (() => true)}));
  const byId = Object.fromEntries(commands.map(c => [c.id, c]));
  const exec = id => { const c = byId[id]; if (c && c.enabled()) c.run(); };
  const menuItem = id => {
    const c = byId[id];
    return {label: c.label, shortcut: c.shortcut, enabled: !!c.enabled(), checked: c.checked?.(), run: c.run};
  };

  let paletteOpen = false;
  function palette() {
    if (paletteOpen) return;
    paletteOpen = true; ++dialogOpen;
    openPalette(host, commands, () => { paletteOpen = false; --dialogOpen; });
  }

  function contextMenu(x, y, cell) {
    const s = interaction.selection;
    const inside = s && cell.x >= s.x0 && cell.x <= s.x1 && cell.y >= s.y0 && cell.y <= s.y1;
    const item = menuItem;
    const items = inside
      ? [{heading: t('menu.selection')}, item('copy'), item('cut'), item('paste'), 'sep', item('clearSelection'), item('clearOutside'), item('randomFill'),
         'sep', item('rotateCw'), item('rotateCcw'), item('flipH'), item('flipV'), 'sep', item('deselect')]
      : [{heading: t('menu.cell')},
         {label: t('cmd.toggleCell'), run: () => run(async () => {
           const v = await engine.call('getCell', [cell.x, cell.y]);
           await engine.call('setCells', ['toggle', [cell.x, cell.y, v ? 0 : 1]]);
         })},
         item('paste'), 'sep', {heading: t('menu.view')}, item('fit'), item('selectAll'), item('toggleRun'), item('step'), 'sep', item('palette')];
    ++dialogOpen;
    openMenu(host, x, y, items);
    const observer = new MutationObserver(() => { if (!host.querySelector('.menu')) { --dialogOpen; observer.disconnect(); } });
    observer.observe(host, {childList: true});
  }

  // ---- Keyboard (plan 9.1) ----
  listen(window, 'keydown', event => {
    if (dialogOpen || event.target.closest?.('input, select, textarea')) return;
    const mod = event.metaKey || event.ctrlKey;
    const k = event.key;
    let id = null;
    if (mod) {
      const lower = k.toLowerCase();
      if (lower === 'k') id = 'palette';
      else if (lower === 'z') id = event.shiftKey ? 'redo' : 'undo';
      else if (lower === 'y') id = 'redo';
      else if (lower === 'c') id = 'copy';
      else if (lower === 'x') id = 'cut';
      else if (lower === 'a') id = 'selectAll';
      else if (lower === 'o') id = 'open';
      else if (lower === 's') id = 'save';
      else return;  // Cmd+V arrives as a paste event
    } else if (event.altKey) return;
    else if (k === ' ') id = 'toggleRun';
    else if (k === 'Escape') { if (!interaction.cancel()) interaction.selection = null; event.preventDefault(); return; }
    else if (k === 'Delete' || k === 'Backspace') id = 'clearSelection';
    else if (k === 'ArrowLeft' || k === 'ArrowRight' || k === 'ArrowUp' || k === 'ArrowDown') {
      const d = (event.shiftKey ? 0.5 : 0.1) * Math.min(view.width, view.height);
      pan(view, k === 'ArrowLeft' ? d : k === 'ArrowRight' ? -d : 0, k === 'ArrowUp' ? d : k === 'ArrowDown' ? -d : 0);
      viewChanged(); event.preventDefault(); return;
    } else {
      id = {n: 'step', N: 'step', b: 'stepBack', B: 'stepBack', '+': 'faster', '=': 'faster', '-': 'slower', '_': 'slower',
        m: 'megacells', M: 'megacells', p: 'catalog', P: 'catalog', f: 'fit', F: 'fit', g: 'goto', G: 'goto', '1': 'toolMove', '2': 'toolDraw', '3': 'toolSelect',
        '4': 'toolLine', '5': 'toolRect', '>': 'rotateCw', '<': 'rotateCcw', '.': null}[k] ?? null;
    }
    if (!id) return;
    event.preventDefault();
    exec(id);
  });

  // ---- Toolbar ----
  listen(host.querySelector('.toolbar'), 'click', event => {
    const action = event.target.closest('[data-action]')?.dataset.action;
    if (!action) return;
    if (action === 'menu') {
      const r = event.target.closest('button').getBoundingClientRect(), H = host.getBoundingClientRect();
      const item = menuItem;
      ++dialogOpen;
      // On compact screens the toolbar hides its secondary buttons; they move here.
      const compact = matchMedia(COMPACT_QUERY).matches
        ? [item('stepBack'), item('redo'), item('fit'), item('open'), item('save'), item('palette'), 'sep'] : [];
      openMenu(host, r.left - H.left, r.bottom - H.top + 6, [...compact, item('soup'), item('rule'), item('topology'), item('goto'), item('clearAll'), 'sep',
        item('analyze'), item('graph'), item('follow'), 'sep', item('theme-system'), item('theme-light'), item('theme-dark'), 'sep', item('grid'), item('rotateView'), item('resetRotation'), item('fullscreen'), 'sep',
        item('exportPng'), item('exportVideo'), item('share'), item('catalog'), item('megacells'), item('dissolve'), 'sep', item('about')]);
      const observer = new MutationObserver(() => { if (!host.querySelector('.menu')) { --dialogOpen; observer.disconnect(); } });
      observer.observe(host, {childList: true});
      return;
    }
    exec(action);
  });
  listen(speedInput, 'input', () => { sliderFill(); placeBubble(); setSpeed(Number(speedInput.value)); });

  // The speed bubble: while the slider is held, the speed above the thumb
  // (below it when the toolbar is at the top), following it.
  // The speed in generations per second and, with megacells, in a second
  // colour, in meta generations per second.
  function showSpeed(target, index) {
    if (!target.firstElementChild) target.innerHTML = '<span></span><span class="mega" hidden></span>';
    const [cells, meta] = target.children;
    cells.textContent = speedText(index);
    meta.hidden = !megaActive;
    meta.title = t('speed.metaTitle');
    if (megaActive) meta.textContent = megaSpeedText(index);
  }
  function sliderFill() {
    const f = Number(speedInput.value) / Number(speedInput.max);
    speedInput.style.setProperty('--fill', `${(f * 100).toFixed(2)}%`);
  }
  function placeBubble() {
    if (speedBubble.hidden) return;
    const r = speedInput.getBoundingClientRect(), h = host.getBoundingClientRect();
    const thumb = parseFloat(getComputedStyle(speedInput).getPropertyValue('--thumb')) || 20;
    const f = Number(speedInput.value) / Number(speedInput.max);
    const x = r.left - h.left + thumb / 2 + f * (r.width - thumb);
    showSpeed(speedBubble, Number(speedInput.value));
    const below = r.top - h.top < 64;
    speedBubble.classList.toggle('below', below);
    const half = speedBubble.offsetWidth / 2;
    const left = Math.max(half + 4, Math.min(h.width - half - 4, x));
    speedBubble.style.left = `${left}px`;
    speedBubble.style.top = `${below ? r.bottom - h.top + 6 : r.top - h.top - 6}px`;
    speedBubble.style.setProperty('--arrow', `${x - left}px`);
  }
  // The slider follows the pointer itself: the thumb jumps to the finger
  // (iOS does not move a range input on a tap) and mouse and touch behave alike.
  function sliderAt(event) {
    const r = speedInput.getBoundingClientRect();
    const thumb = parseFloat(getComputedStyle(speedInput).getPropertyValue('--thumb')) || 20;
    const f = Math.max(0, Math.min(1, (event.clientX - r.left - thumb / 2) / (r.width - thumb)));
    const value = Math.round(f * Number(speedInput.max));
    if (value !== Number(speedInput.value)) { speedInput.value = value; speedInput.dispatchEvent(new Event('input')); }
  }
  listen(speedInput, 'pointerdown', event => {
    if (event.button !== 0) return;
    event.preventDefault();
    speedInput.setPointerCapture(event.pointerId);
    speedBubble.hidden = false;
    sliderAt(event); placeBubble();
  });
  listen(speedInput, 'pointermove', event => { if (speedInput.hasPointerCapture(event.pointerId)) sliderAt(event); });
  listen(speedInput, 'lostpointercapture', () => { speedBubble.hidden = true; });

  // ---- Share link (plan 9.6) ----
  async function share() {
    const b = await engine.call('bounds');
    if (!b) { toast(t('analysis.empty')); return; }
    const info = await run(() => engine.call('copy', [b]));
    if (!info) return;
    clipboardInfo = info;
    const rle = await engine.call('clipboardText');
    const fragment = await encodeShare({rle, rule: latest?.rule ?? 'B3/S23', generation: latest?.generation ?? 0n, view: plainView()});
    if (!fragment) { toast(t('error.shareTooLarge'), {error: true}); return; }
    const url = new URL(location.href);
    url.hash = fragment;
    try { await navigator.clipboard.writeText(url.href); toast(t('toast.linkCopied')); }
    catch { history.replaceState(null, '', url.href); toast(t('toast.linkCopied')); }
  }

  // A share link, at start or pasted into an open tab. Imported once: the
  // hash is removed, so a reload continues from the autosave.
  async function importShare() {
    const shared = await decodeShare(location.hash.slice(1)).catch(() => null);
    history.replaceState(null, '', location.pathname + location.search);
    if (!shared) return false;
    const ok = await run(async () => {
      await engine.call('load', [new TextEncoder().encode(shared.rle), 'rle']);
      if (shared.rule) await engine.call('setRule', [shared.rule]);
      if (shared.generation) await engine.call('setGeneration', [BigInt(shared.generation)]);
      return true;
    });
    if (!ok) return false;
    if (shared.view) { Object.assign(view, shared.view, {ax: BigInt(shared.view.ax), ay: BigInt(shared.view.ay)}); measure(); viewChanged(); }
    else await fitPattern();
    return true;
  }
  listen(window, 'hashchange', () => { if (location.hash.length > 1) importShare(); });

  // ---- Resize ----
  const resizeObserver = new ResizeObserver(() => { measure(); viewChanged(); });
  resizeObserver.observe(host);
  disposers.push(() => resizeObserver.disconnect());
  listen(window, 'resize', () => { measure(); viewChanged(); });

  // ---- Initial content: swap state, launch files, share link, autosave ----
  await engine.call('setSpeed', [settings.speed]);
  let loaded = false;
  if (restore?.mc) {
    await run(() => restoreState(restore));
    loaded = true;
    toast(t('toast.updateApplied'));
  }
  for (const file of launchFiles) { if (await loadPattern(file)) loaded = true; }
  if (!loaded && location.hash.length > 1) loaded = await importShare();
  if (!loaded) {
    const mc = await opfsRead('autosave.mc');
    const meta = await opfsRead('autosave.json');
    if (mc && meta) {
      try {
        const m = JSON.parse(new TextDecoder().decode(meta));
        await restoreState({mc, generation: m.generation, mega: m.mega ?? null, region: m.region ?? null, scale: m.scale});
        if (m.view) { Object.assign(view, m.view, {ax: BigInt(m.view.ax), ay: BigInt(m.view.ay)}); measure(); }
        loaded = true;
      } catch { /* a damaged autosave is ignored */ }
    }
  }
  if (!loaded) {
    // A first visit starts with a small soup so there is something to watch.
    await run(() => engine.call('soup', [{size: 48, density: 0.4, seed: 'welcome', symmetry: 'C1'}]));
    await fitPattern();
  }
  viewChanged();
  renderState(await engine.call('state'));

  // ---- Contract with the shell (plan 5.3) ----
  return {
    isIdle() {
      return !disposed && !latest?.running && !exporting && !dialogOpen && !catalogPanel && !interaction.busy && !interaction.pasting;
    },
    async snapshot() {
      await engine.call('pause');
      const snap = await engine.call('snapshot');
      return {mc: snap.mc, generation: String(snap.generation), mega: snap.mega, region: snap.region, scale: snap.scale, view: plainView()};
    },
    // Files from launchQueue while the app is running.
    async open(files) { for (const file of files) await loadPattern(file); },
    notifyUpdate(apply) {
      updateButton.hidden = false;
      updateButton.onclick = () => { updateButton.hidden = true; apply(); };
    },
    dispose() {
      if (disposed) return;
      disposed = true;
      for (const d of disposers.splice(0)) d();
      engine.call('shutdown').catch(() => {}).finally(() => engine.dispose());
      setTimeout(() => engine.dispose(), 500);
      renderer.terminate();
      root.replaceChildren();
    },
  };
}
