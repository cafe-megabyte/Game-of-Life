// Share links (plan 9.6): small patterns travel in the URL fragment as RLE,
// compressed with deflate-raw and base64url-encoded, together with the rule,
// the generation and the view. Larger patterns cannot be shared this way.

export const SHARE_LIMIT = 2048;

function base64url(bytes) {
  let text = '';
  for (const b of bytes) text += String.fromCharCode(b);
  return btoa(text).replace(/\+/g, '-').replace(/\//g, '_').replace(/=+$/, '');
}
function unbase64url(text) {
  const raw = atob(text.replace(/-/g, '+').replace(/_/g, '/'));
  return Uint8Array.from(raw, c => c.charCodeAt(0));
}
async function pipe(bytes, stream) {
  return new Uint8Array(await new Response(new Blob([bytes]).stream().pipeThrough(stream)).arrayBuffer());
}

// Returns the fragment (without '#'), or null when the pattern is too large.
export async function encodeShare({rle, rule, generation, view}) {
  const body = rle.split('\n').filter(line => !line.startsWith('#')).join('\n');
  const packed = base64url(await pipe(new TextEncoder().encode(body), new CompressionStream('deflate-raw')));
  const params = new URLSearchParams();
  params.set('p', packed);
  params.set('r', rule);
  if (generation) params.set('g', String(generation));
  if (view) params.set('v', [view.ax, view.ay, view.dx.toFixed(3), view.dy.toFixed(3), view.zoom.toFixed(3), view.angle.toFixed(4)].join(','));
  const fragment = params.toString();
  return fragment.length <= SHARE_LIMIT ? fragment : null;
}

export async function decodeShare(fragment) {
  const params = new URLSearchParams(fragment);
  const packed = params.get('p');
  if (!packed) return null;
  const rle = new TextDecoder().decode(await pipe(unbase64url(packed), new DecompressionStream('deflate-raw')));
  const result = {rle, rule: params.get('r'), generation: params.get('g')};
  const v = params.get('v')?.split(',');
  if (v?.length === 6 && /^-?\d+$/.test(v[0]) && /^-?\d+$/.test(v[1])) {
    const [dx, dy, zoom, angle] = v.slice(2).map(Number);
    if ([dx, dy, zoom, angle].every(Number.isFinite)) result.view = {ax: v[0], ay: v[1], dx, dy, zoom, angle};
  }
  return result;
}
