// What the page and the detector's worker send each other.

export interface Point {
  x: number;
  y: number;
}

export interface Detection {
  id: number;
  center: Point;
  /** Clockwise from the tag's top-left corner. */
  corners: Point[];
}

/**
 * The video formats that the detector can read, and their bytes per pixel.
 * Those with one begin with the picture's brightness, which is all it needs,
 * and the rest are RGB in some order.
 */
export const FRAME_FORMATS: Record<string, 1 | 4 | undefined> = {
  NV12: 1,
  I420: 1,
  I422: 1,
  I444: 1,
  RGBA: 4,
  RGBX: 4,
  BGRA: 4,
  BGRX: 4,
};

/** What was found in an image. */
export interface Findings {
  detections: Detection[];
  /** How long the detector spent reading the image's pixels, in ms. */
  readTime: number;
  /** How long it then took to find the tags, in ms. */
  time: number;
  /** When it started and finished, in ms since the epoch. */
  started: number;
  finished: number;
  /** Whether the detector uses SIMD, or is the slower fallback. */
  simd: boolean;
}

/** A tag's cells, row by row: 0 for black, 255 for white, 128 for none. */
export interface TagPattern {
  size: number;
  cells: Uint8Array;
}

export type DetectorRequest =
  | {
      kind: 'detect';
      /** A video frame must be in one of `FRAME_FORMATS`. */
      image: ImageData | VideoFrame;
      family: string;
      bits: number;
      quadDecimate: number;
    }
  | { kind: 'render'; family: string; tag: number };

/** Messages are numbered to match responses with their requests. */
export type DetectorMessage = DetectorRequest & { id: number };

export type DetectorResponse = { id: number } & (
  { result: Findings | TagPattern } | { error: string }
);
