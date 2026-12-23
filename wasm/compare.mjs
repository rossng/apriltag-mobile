// Compares our detector with unmodified upstream on random images of tags, whose
// true positions are known. Run it with `nix run .#compare -- [images] [seed]`
// after changing the detector or updating the apriltag library.

import { resolve } from 'node:path';
import { pathToFileURL } from 'node:url';

/** Tags in each family, and the width in cells between a tag's corners. */
const FAMILIES = [
  { name: 'tag36h11', count: 587, width: 8 },
  { name: 'tag25h9', count: 35, width: 7 },
  { name: 'tag16h5', count: 30, width: 6 },
  { name: 'tagStandard41h12', count: 2115, width: 5 },
  { name: 'tagStandard52h13', count: 48714, width: 6 },
  { name: 'tagCircle21h7', count: 38, width: 5 },
  { name: 'tagCircle49h12', count: 65535, width: 5 },
  { name: 'tagCustom48h12', count: 42211, width: 6 },
];

/** Numbers per detection in the results buffer; see apriltag_wasm.c. */
const STRIDE = 11;

const [upstreamPath, oursPath, imagesArg = '400', seedArg = '1'] =
  process.argv.slice(2);
const images = Number(imagesArg);
const seed = Number(seedArg);
if (!oursPath || !(images > 0) || !Number.isInteger(seed)) {
  console.error('Usage: compare.mjs UPSTREAM.js OURS.js [images] [seed]');
  process.exit(1);
}

const load = async (path) =>
  (await import(pathToFileURL(resolve(path)).href)).default();
const upstream = await load(upstreamPath);
const ours = await load(oursPath);

// Mulberry32, so that a seed always gives the same images.
let state = seed;
function random() {
  state = (state + 0x6d2b79f5) | 0;
  let t = Math.imul(state ^ (state >>> 15), state | 1);
  t = (t + Math.imul(t ^ (t >>> 7), t | 61)) ^ t;
  return ((t ^ (t >>> 14)) >>> 0) / 2 ** 32;
}
const between = (min, max) => min + random() * (max - min);
const integer = (min, max) => Math.floor(between(min, max));

/** Draws a tag in perspective, and returns where it is. */
function drawTag(grey, width, height, family, cell, left, top, background) {
  const id = integer(0, family.count);
  const size = upstream.ccall(
    'atag_render',
    'number',
    ['string', 'number'],
    [family.name, id]
  );
  const start = upstream._atag_image(size, size);
  const cells = upstream.HEAPU8.slice(start, start + size * size);

  const angle = between(0, 2 * Math.PI);
  const scale = (cell / size) * between(0.33, 0.48);
  const cos = Math.cos(angle) / scale;
  const sin = Math.sin(angle) / scale;
  const tiltX = between(-0.25, 0.25) / cell;
  const tiltY = between(-0.25, 0.25) / cell;
  const x = left + cell / 2;
  const y = top + cell / 2;

  /** Converts a point in the image to cells from the tag's centre. */
  const toCells = (px, py) => {
    const dx = px - x;
    const dy = py - y;
    const depth = 1 + tiltX * dx + tiltY * dy;
    return [(cos * dx + sin * dy) / depth, (cos * dy - sin * dx) / depth];
  };
  const shade = (px, py) => {
    const [u, v] = toCells(px, py).map((c) => Math.floor(c + size / 2));
    if (u < -1 || v < -1 || u > size || v > size) return background;
    if (u < 0 || v < 0 || u === size || v === size) return 255;
    const value = cells[v * size + u];
    return value === 128 ? background : value;
  };

  for (let py = Math.floor(top); py < Math.min(top + cell, height); py++) {
    for (let px = Math.floor(left); px < Math.min(left + cell, width); px++) {
      grey[py * width + px] =
        (shade(px + 0.25, py + 0.25) +
          shade(px + 0.75, py + 0.25) +
          shade(px + 0.25, py + 0.75) +
          shade(px + 0.75, py + 0.75)) /
        4;
    }
  }

  /** The furthest that a detected corner is from its true edges, in pixels. */
  const cornerError = (detection) => {
    let error = 0;
    for (let i = 3; i < STRIDE; i += 2) {
      for (const c of toCells(detection[i], detection[i + 1])) {
        const off = Math.abs(Math.abs(c) - family.width / 2) * scale;
        error = Math.max(error, off);
      }
    }
    return error;
  };
  return { id, x, y, reach: cell / 4, cornerError };
}

/** Makes an image of tags with random lighting, blur and noise. */
function makeScene(family) {
  // A few images are tiny, to test the edges.
  const tiny = random() < 0.1;
  const width = tiny ? integer(8, 68) : integer(300, 1000);
  const height = tiny ? integer(8, 68) : integer(200, 700);
  const background = between(60, 250);
  const grey = new Float32Array(width * height).fill(background);
  if (random() < 0.2) {
    const frequency = between(0, 0.3);
    for (let i = 0; i < grey.length; i++) {
      const x = i % width;
      const y = Math.floor(i / width);
      const wave = Math.sin(x * frequency + y * 0.1) * Math.cos(y * 0.17);
      grey[i] = 128 + 100 * wave;
    }
  }

  const tags = [];
  const cell = between(40, 200);
  for (let top = 0; top + cell <= height; top += cell) {
    for (let left = 0; left + cell <= width; left += cell) {
      if (random() < 0.15) continue;
      tags.push(
        drawTag(grey, width, height, family, cell, left, top, background)
      );
    }
  }

  const contrast = between(0.15, 1);
  const brightness = random() * (1 - contrast) * 255;
  const gradient = between(-0.3, 0.3);
  const noise = random() < 0.3 ? 0 : 40 * random() ** 2;
  const blur = random() < 0.5;
  // Clamped, so that values round and saturate as a camera's would.
  const rgba = new Uint8ClampedArray(width * height * 4);
  for (let y = 0; y < height; y++) {
    for (let x = 0; x < width; x++) {
      const i = y * width + x;
      let value = grey[i];
      if (blur && x > 0 && y > 0 && x < width - 1 && y < height - 1) {
        value =
          0.4 * value +
          0.15 *
            (grey[i - 1] + grey[i + 1] + grey[i - width] + grey[i + width]);
      }
      value *= contrast * (1 + gradient * (x / width - 0.5));
      value += brightness + noise * between(-1, 1);
      rgba.set([value + between(0, 3), value, value - 3, 255], 4 * i);
    }
  }
  return { width, height, rgba, tags };
}

function detect(wasm, { width, height, rgba }, family, bits, decimate) {
  wasm.ccall(
    'atag_set_family',
    'number',
    ['string', 'number'],
    [family.name, bits]
  );
  const image = wasm._atag_image(width, height);
  wasm.HEAPU8.set(rgba, image);
  const began = performance.now();
  wasm._atag_make_grey(width, height);
  const count = wasm._atag_detect(width, height, decimate);
  const time = performance.now() - began;
  const start = wasm._atag_results() / Float64Array.BYTES_PER_ELEMENT;
  const detections = Array.from({ length: count }, (_, i) =>
    wasm.HEAPF64.slice(start + i * STRIDE, start + (i + 1) * STRIDE)
  );
  return { time, detections };
}

/** Takes the detection of a tag out of a list, if there is one. */
function take(detections, tag) {
  const i = detections.findIndex(
    ([id, x, y]) =>
      id === tag.id && Math.hypot(x - tag.x, y - tag.y) < tag.reach
  );
  return i < 0 ? undefined : detections.splice(i, 1)[0];
}

const totals = () => ({ time: 0, found: 0, alone: 0, false: 0, errors: [] });
const stats = { upstream: totals(), ours: totals() };
const differences = [];
let placed = 0;

for (let i = 0; i < images; i++) {
  const family = FAMILIES[i % FAMILIES.length];
  const scene = makeScene(family);
  const bits = integer(0, 4);
  const decimate = random() < 0.5 ? 1 : 2;

  // Take turns to go first, so that neither always has a warmer cache.
  const run = (wasm) => detect(wasm, scene, family, bits, decimate);
  let theirs, mine;
  if (i % 2) {
    theirs = run(upstream);
    mine = run(ours);
  } else {
    mine = run(ours);
    theirs = run(upstream);
  }
  stats.upstream.time += theirs.time;
  stats.ours.time += mine.time;

  placed += scene.tags.length;
  for (const tag of scene.tags) {
    const a = take(theirs.detections, tag);
    const b = take(mine.detections, tag);
    if (a) stats.upstream.found++;
    if (b) stats.ours.found++;
    if (a && !b) stats.upstream.alone++;
    if (b && !a) stats.ours.alone++;
    if (!a || !b) continue;
    stats.upstream.errors.push(tag.cornerError(a));
    stats.ours.errors.push(tag.cornerError(b));
    differences.push(Math.max(...a.map((v, j) => Math.abs(v - b[j]))));
  }
  // Whatever is left isn't one of the tags.
  stats.upstream.false += theirs.detections.length;
  stats.ours.false += mine.detections.length;
}

const mean = (values) => values.reduce((a, b) => a + b, 0) / values.length;
const quantile = (values, q) =>
  values.toSorted((a, b) => a - b)[Math.floor(q * (values.length - 1))];
const summary = (s) => ({
  'ms per image': (s.time / images).toFixed(2),
  'tags found': s.found,
  'found only by this': s.alone,
  'false detections': s.false,
  'mean corner error, px': mean(s.errors).toFixed(3),
  '99% corner error, px': quantile(s.errors, 0.99).toFixed(3),
});
const over = (px) =>
  ((100 * differences.filter((d) => d > px).length) / differences.length)
    .toFixed(2)
    .concat('%');

console.log(`${images} images of ${placed} tags, seed ${seed}`);
console.table({
  upstream: summary(stats.upstream),
  ours: summary(stats.ours),
});
console.log(`Speedup: ${(stats.upstream.time / stats.ours.time).toFixed(2)}x`);
console.log(
  `Tags found by both that differ by over 0.01 px: ${over(0.01)}, ` +
    `0.1 px: ${over(0.1)}, 1 px: ${over(1)}, ` +
    `most: ${quantile(differences, 1).toFixed(2)} px`
);
