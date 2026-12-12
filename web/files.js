import {t} from './i18n.js';

// Opening and saving patterns (plan 9.2): the File System Access API with
// <input>/<a download> as the fallback, drag and drop, pasted text, PNG
// files with an embedded pattern, launchQueue handles, and the OPFS autosave.

export const SAVE_FORMATS = {
  rle: {ext: '.rle', mime: 'application/x-life-rle', labelKey: 'format.rle'},
  mc: {ext: '.mc', mime: 'application/x-life-macrocell', labelKey: 'format.mc'},
  cells: {ext: '.cells', mime: 'text/plain', labelKey: 'format.cells'},
  life106: {ext: '.lif', mime: 'text/plain', labelKey: 'format.life106'},
};
// Exports that are not patterns.
const EXPORT_TYPES = {png: {ext: '.png', mime: 'image/png'}, mp4: {ext: '.mp4', mime: 'video/mp4'}};
export const OPEN_EXTENSIONS = ['.rle', '.mc', '.lif', '.life', '.cells', '.txt', '.png'];
// The tEXt/iTXt keyword under which PNG exports embed the pattern.
export const PNG_KEYWORD = 'GameOfLife-Pattern';

// ---- PNG text chunks -----------------------------------------------------------------

// Returns the embedded pattern text of a PNG, or null.
export async function patternFromPng(bytes) {
  const signature = [137, 80, 78, 71, 13, 10, 26, 10];
  if (bytes.length < 8 || signature.some((b, i) => bytes[i] !== b)) return null;
  const view = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
  const latin1 = new TextDecoder('latin1'), utf8 = new TextDecoder();
  for (let at = 8; at + 8 <= bytes.length;) {
    const length = view.getUint32(at), type = latin1.decode(bytes.subarray(at + 4, at + 8));
    const data = bytes.subarray(at + 8, at + 8 + length);
    at += 12 + length;
    if (type === 'IEND') break;
    if (type !== 'tEXt' && type !== 'iTXt' && type !== 'zTXt') continue;
    const zero = data.indexOf(0);
    if (zero < 0 || latin1.decode(data.subarray(0, zero)) !== PNG_KEYWORD) continue;
    if (type === 'tEXt') return latin1.decode(data.subarray(zero + 1));
    if (type === 'zTXt') return utf8.decode(await inflate(data.subarray(zero + 2)));
    // iTXt: keyword\0 compressed-flag method language\0 translated\0 text
    const compressed = data[zero + 1] === 1;
    let p = zero + 3;
    p = data.indexOf(0, p) + 1;   // language tag
    p = data.indexOf(0, p) + 1;   // translated keyword
    const text = data.subarray(p);
    return utf8.decode(compressed ? await inflate(text) : text);
  }
  return null;
}

async function inflate(bytes) {
  const stream = new Blob([bytes]).stream().pipeThrough(new DecompressionStream('deflate'));
  return new Uint8Array(await new Response(stream).arrayBuffer());
}

// ---- Reading -------------------------------------------------------------------------------

// Turns a File (or {name, bytes}) into pattern bytes, unpacking PNGs.
export async function readPatternFile(file) {
  // A File or Blob (Blob.bytes() is a method in newer browsers, so test the
  // type, not the property), or an in-memory {name, bytes}.
  const bytes = file instanceof Blob ? new Uint8Array(await file.arrayBuffer()) : file.bytes;
  const name = file.name ?? '';
  if (/\.png$/i.test(name) || (bytes[0] === 137 && bytes[1] === 80)) {
    const text = await patternFromPng(bytes);
    if (text === null) return null;
    return {name, bytes: new TextEncoder().encode(text)};
  }
  return {name, bytes};
}

export async function pickFiles() {
  if (window.showOpenFilePicker) {
    try {
      const handles = await window.showOpenFilePicker({multiple: false, excludeAcceptAllOption: false,
        types: [{description: t('files.patterns'), accept: {'application/octet-stream': OPEN_EXTENSIONS}}]});
      return Promise.all(handles.map(h => h.getFile()));
    } catch (error) {
      if (error?.name === 'AbortError') return [];
      // Fall back to <input> when the picker is unavailable in this context.
    }
  }
  return new Promise(resolve => {
    const input = document.createElement('input');
    input.type = 'file';
    // iOS and Android map `accept` to known file types; .rle, .mc, .lif and
    // .cells are unknown there and would be greyed out. Touch devices get
    // every file, and the loader detects the format from the content.
    if (!matchMedia('(pointer: coarse)').matches) input.accept = OPEN_EXTENSIONS.join(',');
    input.addEventListener('change', () => resolve([...input.files]), {once: true});
    input.addEventListener('cancel', () => resolve([]), {once: true});
    input.click();
  });
}

// ---- Writing ----------------------------------------------------------------------------------

export async function saveBytes(bytes, name, format) {
  const info = SAVE_FORMATS[format] ?? EXPORT_TYPES[format];
  if (!name.toLowerCase().endsWith(info.ext)) name += info.ext;
  if (window.showSaveFilePicker) {
    try {
      const handle = await window.showSaveFilePicker({suggestedName: name,
        types: [{description: name, accept: {[info.mime]: [info.ext]}}]});
      const writable = await handle.createWritable();
      await writable.write(bytes);
      await writable.close();
      return handle.name;
    } catch (error) {
      if (error?.name === 'AbortError') return null;
    }
  }
  const url = URL.createObjectURL(new Blob([bytes], {type: info.mime}));
  const a = document.createElement('a');
  a.href = url; a.download = name;
  document.body.append(a); a.click(); a.remove();
  setTimeout(() => URL.revokeObjectURL(url), 30000);
  return name;
}

// ---- Origin private file system (autosave, plan 9.2) -------------------------------------------

async function opfsDirectory() {
  if (!navigator.storage?.getDirectory) return null;
  try { return await navigator.storage.getDirectory(); } catch { return null; }
}
export async function opfsWrite(name, data) {
  const dir = await opfsDirectory();
  if (!dir) return false;
  const handle = await dir.getFileHandle(name, {create: true});
  if (handle.createWritable) {
    const w = await handle.createWritable();
    await w.write(data);
    await w.close();
    return true;
  }
  return false;
}
export async function opfsRead(name) {
  const dir = await opfsDirectory();
  if (!dir) return null;
  try { return new Uint8Array(await (await (await dir.getFileHandle(name)).getFile()).arrayBuffer()); }
  catch { return null; }
}
