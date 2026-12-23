import type { Detection, Point } from './detector';
import {
  GLOW_SPREADS,
  LABEL_HEIGHT,
  LABEL_PADDING,
  labelFont,
  LINE_WIDTH,
  MARK_RADIUS,
  stampsFor,
  type StampStyle,
} from './stamps';

/** A canvas for reading the pixels of pictures drawn to it. */
export function createSurface(): CanvasRenderingContext2D {
  return document
    .createElement('canvas')
    .getContext('2d', { willReadFrequently: true })!;
}

const scratch = createSurface();

/** Reads the pixels of a video frame or image, leaving it on `surface`. */
export function pixels(
  source: CanvasImageSource,
  width: number,
  height: number,
  surface = scratch
): ImageData {
  surface.canvas.width = width;
  surface.canvas.height = height;
  surface.drawImage(source, 0, 0);
  return surface.getImageData(0, 0, width, height);
}

/** How tag IDs are sized: fitted to each tag, or a fixed on-screen size. */
export type LabelSize = 'auto' | 'small' | 'medium' | 'large';

export const LABEL_SIZES: Record<LabelSize, string> = {
  auto: 'Auto',
  small: 'Small',
  medium: 'Medium',
  large: 'Large',
};

/** Font sizes in CSS pixels. */
const FIXED_FONT = { small: 11, medium: 15, large: 21 };
const AUTO_FONT = { min: 10, max: 28 };
const FOCUSED_FONT = 18;

export interface Size {
  width: number;
  height: number;
}

/** Maps image pixels onto a canvas: canvas = image × scale + (x, y). */
export interface View {
  scale: number;
  x: number;
  y: number;
}

/** The view that fits an image into a box, as CSS object-fit does. */
export function fitView(image: Size, box: Size, cover: boolean): View {
  const fit = cover ? Math.max : Math.min;
  const scale = fit(box.width / image.width, box.height / image.height);
  return {
    scale,
    x: (box.width - image.width * scale) / 2,
    y: (box.height - image.height * scale) / 2,
  };
}

/** What to draw over an image. */
export interface Scene {
  detections: Detection[];
  /** IDs to highlight as duplicates. */
  duplicateIds: number[];
  /** Picks out the tags being searched for, if any, dimming the rest. */
  isSought?: (id: number) => boolean;
  labelSize: LabelSize;
  /** A point, in image pixels, whose tag's ID is brought to the front. */
  focus?: Point | null;
}

/**
 * Draws a scene, over `image` if given, placed on the canvas by `view`.
 * `cssPixel` is how many image pixels one CSS pixel covers on screen, which
 * keeps outlines and labels the same on-screen size at any zoom.
 */
export function drawScene(
  ctx: CanvasRenderingContext2D,
  { detections, duplicateIds, isSought, labelSize, focus }: Scene,
  view: View,
  cssPixel: number,
  image?: CanvasImageSource
): void {
  ctx.save();
  ctx.setTransform(view.scale, 0, 0, view.scale, view.x, view.y);
  if (image) {
    // Show pixels crisply once they're big enough to make out.
    ctx.imageSmoothingEnabled = view.scale < 2;
    ctx.drawImage(image, 0, 0);
  }

  const duplicates = new Set(duplicateIds);
  const tags = detections.map((detection) => {
    const style = duplicates.has(detection.id) ? DUPLICATE : NORMAL;
    // Duplicates stay red, as a warning, but fainter.
    const dimmed = isSought ? !isSought(detection.id) : false;
    return {
      detection,
      style,
      look: dimmed && style === NORMAL ? DIMMED : style,
      alpha: dimmed ? DIMMED_ALPHA : 1,
      badge: badge(ctx, detection, labelSize, cssPixel),
    };
  });

  ctx.imageSmoothingEnabled = true;
  const stamps = stampsFor(STYLES, view.scale * cssPixel);
  for (const { detection, look, alpha } of tags) {
    ctx.globalAlpha = alpha;
    tint(ctx, detection, look);
    stamps.outline(ctx, detection.corners, look, cssPixel);
  }

  // Labels go above every outline, with the focused one on top of the rest.
  // They stay opaque, as see-through labels are muddy and hard to read.
  ctx.globalAlpha = 1;
  const focused = focus ? tagAt(tags, focus) : undefined;
  for (const tag of tags) {
    if (tag === focused) continue;
    const { text, center } = tag.badge;
    stamps.label(ctx, text, center, tag.badge, tag.look, cssPixel);
  }
  if (focused) {
    const { detection, style } = focused;
    const fontSize = Math.max(focused.badge.fontSize, FOCUSED_FONT * cssPixel);
    drawFocusedOutline(ctx, detection, style, cssPixel);
    drawFocusedBadge(
      ctx,
      badge(ctx, detection, fontSize, cssPixel),
      style,
      cssPixel
    );
  }
  ctx.restore();
}

/**
 * Captures an image with its scene drawn over it as a PNG, at the image's
 * full resolution, with labels sized as they appear on screen.
 */
export function snapshot(
  image: CanvasImageSource,
  { width, height }: Size,
  scene: Scene,
  cssPixel: number
): Promise<Blob> {
  const out = document.createElement('canvas');
  Object.assign(out, { width, height });
  drawScene(
    out.getContext('2d')!,
    scene,
    { scale: 1, x: 0, y: 0 },
    cssPixel,
    image
  );
  return new Promise((resolve, reject) =>
    out.toBlob(
      (blob) => (blob ? resolve(blob) : reject(new Error('Snapshot failed'))),
      'image/png'
    )
  );
}

const drawable = new WeakMap<ImageData, HTMLCanvasElement>();

/** Image data as something that can be drawn scaled, which ImageData can't. */
export function drawableImage(image: ImageData): HTMLCanvasElement {
  let canvas = drawable.get(image);
  if (!canvas) {
    canvas = document.createElement('canvas');
    Object.assign(canvas, { width: image.width, height: image.height });
    canvas.getContext('2d')!.putImageData(image, 0, 0);
    drawable.set(image, canvas);
  }
  return canvas;
}

type Style = StampStyle & { fill: string };

interface Badge {
  text: string;
  center: Point;
  fontSize: number;
  width: number;
  height: number;
}

const textWidths = new Map<string, number>();

/** A label's width per pixel of font size, measured once per label. */
function textWidth(ctx: CanvasRenderingContext2D, text: string): number {
  let width = textWidths.get(text);
  if (width === undefined) {
    ctx.font = labelFont(100);
    width = ctx.measureText(text).width / 100;
    textWidths.set(text, width);
  }
  return width;
}

/**
 * Lays out a tag's ID badge. Automatic sizing fits the badge inside the tag,
 * so long IDs on small tags don't spill onto their neighbours, within limits
 * that keep it legible and not too large.
 */
function badge(
  ctx: CanvasRenderingContext2D,
  { id, center, corners }: Detection,
  size: LabelSize | number,
  scale: number
): Badge {
  const text = String(id);
  const width = textWidth(ctx, text);

  let fontSize: number;
  if (typeof size === 'number') {
    fontSize = size;
  } else if (size === 'auto') {
    const room = 2 * inradius(center, corners) * 0.85;
    const fitted = room / Math.max(width + LABEL_PADDING, LABEL_HEIGHT);
    fontSize = Math.min(
      Math.max(fitted, AUTO_FONT.min * scale),
      AUTO_FONT.max * scale
    );
  } else {
    fontSize = FIXED_FONT[size] * scale;
  }

  return {
    text,
    center,
    fontSize,
    width: (width + LABEL_PADDING) * fontSize,
    height: LABEL_HEIGHT * fontSize,
  };
}

/** The distance from a tag's centre to its nearest edge. */
function inradius(center: Point, corners: Point[]): number {
  return Math.min(
    ...corners.map((a, i) => {
      const b = corners[(i + 1) % corners.length];
      const length = Math.hypot(b.x - a.x, b.y - a.y);
      const cross =
        (b.x - a.x) * (center.y - a.y) - (b.y - a.y) * (center.x - a.x);
      return length ? Math.abs(cross) / length : 0;
    })
  );
}

/** The tag whose outline or badge contains a point, nearest first. */
function tagAt<T extends { detection: Detection; badge: Badge }>(
  tags: T[],
  point: Point
): T | undefined {
  const hits = tags.filter(
    ({ detection, badge }) =>
      contains(detection.corners, point) ||
      (Math.abs(point.x - badge.center.x) <= badge.width / 2 &&
        Math.abs(point.y - badge.center.y) <= badge.height / 2)
  );
  const distance = ({ detection: { center } }: T) =>
    Math.hypot(center.x - point.x, center.y - point.y);
  return hits.sort((a, b) => distance(a) - distance(b))[0];
}

/** Whether a convex polygon contains a point. */
function contains(polygon: Point[], { x, y }: Point): boolean {
  let sign = 0;
  for (let i = 0; i < polygon.length; i++) {
    const a = polygon[i];
    const b = polygon[(i + 1) % polygon.length];
    const cross = Math.sign((b.x - a.x) * (y - a.y) - (b.y - a.y) * (x - a.x));
    if (cross && sign && cross !== sign) return false;
    sign ||= cross;
  }
  return true;
}

/** Fills a tag with a faint colour, leaving its outline as the path. */
function tint(
  ctx: CanvasRenderingContext2D,
  { corners }: Detection,
  { fill }: Style
): void {
  ctx.beginPath();
  for (const { x, y } of corners) ctx.lineTo(x, y);
  ctx.closePath();
  if (fill === 'transparent') return;
  ctx.fillStyle = fill;
  ctx.fill();
}

// The focused tag is drawn with paths, not stamps: they're slower, but there's
// only one.

function drawFocusedOutline(
  ctx: CanvasRenderingContext2D,
  detection: Detection,
  style: Style,
  scale: number
): void {
  tint(ctx, detection, style);
  ctx.lineJoin = 'round';
  glow(ctx, style, scale, 3);
  ctx.strokeStyle = style.color;
  ctx.lineWidth = 3 * scale;
  ctx.stroke();

  // Marks the tag's top-left corner to show its orientation.
  const [{ x, y }] = detection.corners;
  ctx.fillStyle = style.corner;
  ctx.beginPath();
  ctx.arc(x, y, MARK_RADIUS * scale, 0, 2 * Math.PI);
  ctx.fill();
}

/**
 * Strokes the current path with wide, faint lines for a neon glow. Canvas
 * shadows look similar but are very slow in Firefox, where they made
 * pinch-zooming lag.
 */
function glow(
  ctx: CanvasRenderingContext2D,
  style: Style,
  scale: number,
  lineWidth: number
): void {
  // Layers of a faint colour build up into a soft fade.
  ctx.strokeStyle = style.glow;
  for (const spread of GLOW_SPREADS) {
    ctx.lineWidth = (lineWidth + spread) * scale;
    ctx.stroke();
  }
}

function drawFocusedBadge(
  ctx: CanvasRenderingContext2D,
  { text, center, fontSize, width, height }: Badge,
  style: Style,
  scale: number
): void {
  ctx.beginPath();
  ctx.roundRect(
    center.x - width / 2,
    center.y - height / 2,
    width,
    height,
    height / 2
  );
  glow(ctx, style, scale, LINE_WIDTH);
  ctx.fillStyle = style.color;
  ctx.fill();

  ctx.font = labelFont(fontSize);
  ctx.textAlign = 'center';
  ctx.textBaseline = 'middle';
  ctx.fillStyle = '#06060c';
  ctx.fillText(text, center.x, center.y + fontSize * 0.05);
}

/** Tags that aren't being searched for are grey, unlit and faintly outlined. */
const DIMMED_ALPHA = 0.5;

const NORMAL: Style = {
  color: '#2ef2ff',
  glow: 'rgba(46, 242, 255, 0.07)',
  fill: 'rgba(46, 242, 255, 0.08)',
  corner: '#ff3fd8',
};
const DIMMED: Style = {
  color: '#9097bd',
  glow: 'transparent',
  fill: 'transparent',
  corner: '#9097bd',
};
const DUPLICATE: Style = {
  color: '#ff4d6a',
  glow: 'rgba(255, 77, 106, 0.07)',
  fill: 'rgba(255, 77, 106, 0.12)',
  corner: '#ffb547',
};
const STYLES = [NORMAL, DIMMED, DUPLICATE];
