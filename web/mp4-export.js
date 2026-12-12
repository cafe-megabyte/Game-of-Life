// MP4 export (plan 9.6): H.264 through WebCodecs, muxed into a minimal MP4
// (ftyp, moov, one mdat chunk) without any library. Frames are drawn by the
// caller onto an OffscreenCanvas, one per call to `add`.

const CODECS = ['avc1.640028', 'avc1.4d0028', 'avc1.42e01f'];  // High 4.0, Main 4.0, Baseline 3.1

// Returns null when the browser cannot encode H.264 at this size.
export async function createVideoEncoder({width, height, fps}) {
  if (!globalThis.VideoEncoder || !globalThis.VideoFrame) return null;
  let config = null;
  for (const codec of CODECS) {
    const candidate = {codec, width, height, framerate: fps, bitrate: Math.round(width * height * fps * 0.15),
      avc: {format: 'avc'}, latencyMode: 'quality'};
    const support = await VideoEncoder.isConfigSupported(candidate).catch(() => null);
    if (support?.supported) { config = candidate; break; }
  }
  if (!config) return null;
  const samples = [];
  let description = null, failure = null;
  const encoder = new VideoEncoder({
    output(chunk, metadata) {
      if (metadata?.decoderConfig?.description) description = new Uint8Array(metadata.decoderConfig.description.slice(0));
      const data = new Uint8Array(chunk.byteLength);
      chunk.copyTo(data);
      samples.push({data, key: chunk.type === 'key'});
    },
    error(error) { failure = error; },
  });
  encoder.configure(config);
  let index = 0;
  return {
    async add(canvas) {
      if (failure) throw failure;
      const frame = new VideoFrame(canvas, {timestamp: Math.round(index * 1e6 / fps), duration: Math.round(1e6 / fps)});
      encoder.encode(frame, {keyFrame: index % (2 * fps) === 0});
      frame.close();
      ++index;
      // Back-pressure: keep the encoder queue short.
      while (encoder.encodeQueueSize > 4) await new Promise(resolve => setTimeout(resolve, 2));
    },
    async finish() {
      await encoder.flush();
      encoder.close();
      if (failure) throw failure;
      if (!description || !samples.length) throw new Error('no video data');
      return muxMp4({width, height, fps, description, samples});
    },
    cancel() { try { encoder.close(); } catch { /* already closed */ } },
  };
}

// ---- MP4 boxes ----------------------------------------------------------------------------

function bytes(...parts) {
  const list = parts.map(p => p instanceof Uint8Array ? p : Uint8Array.from(p));
  const out = new Uint8Array(list.reduce((n, p) => n + p.length, 0));
  let at = 0;
  for (const p of list) { out.set(p, at); at += p.length; }
  return out;
}
const u8 = v => [v & 255];
const u16 = v => [(v >>> 8) & 255, v & 255];
const u32 = v => [(v >>> 24) & 255, (v >>> 16) & 255, (v >>> 8) & 255, v & 255];
const ascii = s => Array.from(s, c => c.charCodeAt(0));
const zeros = n => new Array(n).fill(0);
const box = (type, ...payload) => { const body = bytes(...payload); return bytes(u32(body.length + 8), ascii(type), body); };
const fullBox = (type, version, flags, ...payload) => box(type, u8(version), [(flags >>> 16) & 255, (flags >>> 8) & 255, flags & 255], ...payload);
const MATRIX = [...u32(0x00010000), ...u32(0), ...u32(0), ...u32(0), ...u32(0x00010000), ...u32(0), ...u32(0), ...u32(0), ...u32(0x40000000)];

export function muxMp4({width, height, fps, description, samples}) {
  const n = samples.length;
  const duration = n;            // media timescale = fps, one tick per frame
  const movieDuration = Math.round(n * 1000 / fps);
  const keys = samples.map((s, i) => s.key ? i + 1 : 0).filter(Boolean);
  const moov = chunkOffset => box('moov',
    fullBox('mvhd', 0, 0, u32(0), u32(0), u32(1000), u32(movieDuration), u32(0x00010000), u16(0x0100), zeros(10), MATRIX, zeros(24), u32(2)),
    box('trak',
      fullBox('tkhd', 0, 3, u32(0), u32(0), u32(1), u32(0), u32(movieDuration), zeros(8), u16(0), u16(0), u16(0), u16(0), MATRIX,
        u32(width << 16), u32(height << 16)),
      box('mdia',
        fullBox('mdhd', 0, 0, u32(0), u32(0), u32(fps), u32(duration), u16(0x55c4), u16(0)),
        fullBox('hdlr', 0, 0, u32(0), ascii('vide'), zeros(12), ascii('VideoHandler'), [0]),
        box('minf',
          fullBox('vmhd', 0, 1, u16(0), zeros(6)),
          box('dinf', fullBox('dref', 0, 0, u32(1), fullBox('url ', 0, 1))),
          box('stbl',
            fullBox('stsd', 0, 0, u32(1),
              box('avc1', zeros(6), u16(1), zeros(16), u16(width), u16(height), u32(0x00480000), u32(0x00480000), u32(0), u16(1),
                zeros(32), u16(0x0018), u16(0xffff), box('avcC', description))),
            fullBox('stts', 0, 0, u32(1), u32(n), u32(1)),
            fullBox('stss', 0, 0, u32(keys.length), ...keys.map(u32)),
            fullBox('stsc', 0, 0, u32(1), u32(1), u32(n), u32(1)),
            fullBox('stsz', 0, 0, u32(0), u32(n), ...samples.map(s => u32(s.data.length))),
            fullBox('stco', 0, 0, u32(1), u32(chunkOffset)))))));
  const ftyp = box('ftyp', ascii('isom'), u32(0x200), ascii('isom'), ascii('iso2'), ascii('avc1'), ascii('mp41'));
  const size = moov(0).length;   // the offset's value does not change the size
  const mdatBody = bytes(...samples.map(s => s.data));
  return bytes(ftyp, moov(ftyp.length + size + 8), u32(mdatBody.length + 8), ascii('mdat'), mdatBody);
}
