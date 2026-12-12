// PNG export with the pattern embedded (plan 9.6): the image shows the cells
// of the pattern's bounding box; an iTXt chunk carries the RLE text so the
// PNG opens again as a pattern (files.js reads it back).

const CRC_TABLE = (() => {
  const table = new Uint32Array(256);
  for (let n = 0; n < 256; ++n) {
    let c = n;
    for (let k = 0; k < 8; ++k) c = c & 1 ? 0xedb88320 ^ (c >>> 1) : c >>> 1;
    table[n] = c >>> 0;
  }
  return table;
})();
export function crc32(bytes, crc = 0xffffffff) {
  for (const b of bytes) crc = CRC_TABLE[(crc ^ b) & 255] ^ (crc >>> 8);
  return (crc ^ 0xffffffff) >>> 0;
}

// An uncompressed iTXt chunk: keyword\0 flag(0) method(0) language\0 translated\0 text.
export function itxtChunk(keyword, text) {
  const enc = new TextEncoder();
  const data = new Uint8Array([...enc.encode(keyword), 0, 0, 0, 0, 0, ...enc.encode(text)]);
  const chunk = new Uint8Array(12 + data.length);
  const view = new DataView(chunk.buffer);
  view.setUint32(0, data.length);
  chunk.set(enc.encode('iTXt'), 4);
  chunk.set(data, 8);
  view.setUint32(8 + data.length, crc32(chunk.subarray(4, 8 + data.length)));
  return chunk;
}

// Inserts a chunk before IEND.
export function insertChunk(png, chunk) {
  const end = png.length - 12;
  const out = new Uint8Array(png.length + chunk.length);
  out.set(png.subarray(0, end));
  out.set(chunk, end);
  out.set(png.subarray(end), end + chunk.length);
  return out;
}

const MAX_SIDE = 4096;

// info: {width, height (BigInt), cells: Int32Array of x, y pairs}.
export async function exportPng(info, rle, {dead, alive, keyword}) {
  const w = Number(info.width), h = Number(info.height);
  const scale = Math.max(1, Math.min(16, Math.floor(1024 / Math.max(w, h))));
  const margin = scale;
  const W = w * scale + 2 * margin, H = h * scale + 2 * margin;
  if (W > MAX_SIDE || H > MAX_SIDE) throw Object.assign(new Error('too large'), {code: 11});
  const canvas = new OffscreenCanvas(W, H);
  const c = canvas.getContext('2d');
  c.fillStyle = dead; c.fillRect(0, 0, W, H);
  c.fillStyle = alive;
  for (let i = 0; i < info.cells.length; i += 2) c.fillRect(margin + info.cells[i] * scale, margin + info.cells[i + 1] * scale, scale, scale);
  const blob = await canvas.convertToBlob({type: 'image/png'});
  const png = new Uint8Array(await blob.arrayBuffer());
  return insertChunk(png, itxtChunk(keyword, rle));
}
