// Runs the WebAssembly detector off the main thread. See detector.ts.

import {
  FRAME_FORMATS,
  type DetectorMessage,
  type DetectorRequest,
  type DetectorResponse,
  type Findings,
  type TagPattern,
} from './detector-messages';

/** Numbers per detection in the results buffer; see wasm/apriltag_wasm.c. */
const STRIDE = 11;

/** A module that uses SIMD, so is only valid in browsers that support it. */
const SIMD_TEST = new Uint8Array([
  0, 97, 115, 109, 1, 0, 0, 0, 1, 5, 1, 96, 0, 1, 123, 3, 2, 1, 0, 10, 10, 1, 8,
  0, 65, 0, 253, 15, 253, 98, 11,
]);

const simd = WebAssembly.validate(SIMD_TEST);

/** Loads the detector, or a slower one in browsers without SIMD. */
async function load() {
  const { default: createModule } = simd
    ? await import('./apriltag/apriltag_wasm.js')
    : await import('./apriltag/apriltag_wasm_fallback.js');
  return createModule();
}

// Load the module without top-level await, so that requests sent while it
// loads aren't dropped before the message handler is installed.
const ready = load();

/** Where video frames are copied to be read, reused between them. */
let frameData = new Uint8Array(0);

// Reading a video frame takes time to complete, so finish each request before
// starting the next, as they share the module's memory.
let queue = Promise.resolve();
self.onmessage = ({ data }: MessageEvent<DetectorMessage>) => {
  queue = queue.then(() => respond(data));
};

async function respond(data: DetectorMessage): Promise<void> {
  let response: DetectorResponse;
  try {
    const wasm = await ready;
    response = {
      id: data.id,
      result:
        data.kind === 'detect'
          ? await detect(wasm, data)
          : renderTag(wasm, data),
    };
  } catch (e) {
    response = { id: data.id, error: String(e) };
  }
  self.postMessage(response);
}

type Wasm = Awaited<typeof ready>;

/** Puts an image in the module's image buffer, in greyscale. */
async function readImage(
  wasm: Wasm,
  image: ImageData | VideoFrame
): Promise<{ width: number; height: number }> {
  if ('data' in image) {
    const { width, height, data } = image;
    // This can grow WASM memory, which replaces the HEAP* views, so only use
    // them afterwards.
    const imagePtr = wasm._atag_image(width, height);
    wasm.HEAPU8.set(data, imagePtr);
    wasm._atag_make_grey(width, height);
    return { width, height };
  }

  try {
    const { width, height } = image.visibleRect!;
    const bytes = FRAME_FORMATS[image.format!];
    if (!bytes) throw new Error(`Unsupported format: ${image.format}`);
    const size = image.allocationSize();
    if (frameData.length < size) frameData = new Uint8Array(size);
    const [{ offset, stride }] = await image.copyTo(frameData);
    const imagePtr = wasm._atag_image(width, height);
    for (let y = 0; y < height; y++) {
      const start = offset + y * stride;
      wasm.HEAPU8.set(
        frameData.subarray(start, start + width * bytes),
        imagePtr + y * width * bytes
      );
    }
    if (bytes === 4) wasm._atag_make_grey(width, height);
    return { width, height };
  } finally {
    // The camera can only have a few frames in use at once.
    image.close();
  }
}

async function detect(
  wasm: Wasm,
  {
    image,
    family,
    bits,
    quadDecimate,
  }: Extract<DetectorRequest, { kind: 'detect' }>
): Promise<Findings> {
  const began = performance.now();
  const { width, height } = await readImage(wasm, image);
  const read = performance.now();
  // Only reconfigures the detector when the family or bits change.
  const status = wasm.ccall(
    'atag_set_family',
    'number',
    ['string', 'number'],
    [family, bits]
  );
  if (status !== 0) throw new Error(`Unsupported: ${family}, ${bits} bits`);

  // This can grow WASM memory too.
  const count = wasm._atag_detect(width, height, quadDecimate);
  const start = wasm._atag_results() / Float64Array.BYTES_PER_ELEMENT;
  const r = wasm.HEAPF64.subarray(start, start + count * STRIDE);

  const detections = Array.from({ length: count }, (_, i) => {
    const at = (j: number) => r[i * STRIDE + j];
    return {
      id: at(0),
      center: { x: at(1), y: at(2) },
      corners: [0, 1, 2, 3].map((c) => ({
        x: at(3 + 2 * c),
        y: at(4 + 2 * c),
      })),
    };
  });
  return {
    detections,
    readTime: read - began,
    time: performance.now() - read,
    started: performance.timeOrigin + began,
    finished: performance.timeOrigin + performance.now(),
    simd,
  };
}

function renderTag(
  wasm: Wasm,
  { family, tag }: Extract<DetectorRequest, { kind: 'render' }>
): TagPattern {
  const size = wasm.ccall(
    'atag_render',
    'number',
    ['string', 'number'],
    [family, tag]
  );
  if (size < 0) throw new Error(`Unknown tag: ${family} #${tag}`);
  // Same size again, so this returns the buffer without changing it.
  const ptr = wasm._atag_image(size, size);
  return { size, cells: wasm.HEAPU8.slice(ptr, ptr + size * size) };
}
