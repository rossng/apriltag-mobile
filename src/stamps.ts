// Ready-made pieces of outlines and labels, to stretch into place.
//
// Browsers work out how to fill and stroke a path again whenever it changes
// shape, as tags' outlines do whenever the camera moves. In Firefox on a phone,
// that drops the page to around 20 frames a second. Copying parts of an image
// is quick however they're stretched, as long as they're all from one image.

import type { Point } from './detector';

export interface StampStyle {
  color: string;
  /** The colour of each layer of glow. */
  glow: string;
  /** The colour of the mark on a tag's first corner. */
  corner: string;
}

/** An outline's width in CSS pixels, and how much wider each layer of glow is. */
export const LINE_WIDTH = 2;
export const GLOW_SPREADS = [14, 10, 6, 3];
/** The radius of the mark on a tag's first corner, in CSS pixels. */
export const MARK_RADIUS = 3.5;

/** A label's size, relative to its font size. */
export const LABEL_PADDING = 0.9;
export const LABEL_HEIGHT = 1.5;
const LABEL_FILL = 'rgba(6, 6, 12, 0.85)';

export function labelFont(size: number): string {
  return `600 ${size}px ui-monospace, Menlo, Consolas, monospace`;
}

/** Where a stamp is on its sheet, in the sheet's pixels. */
interface Stamp {
  x: number;
  y: number;
  width: number;
  height: number;
}

interface LabelStamps {
  /** The font size they're drawn at, in CSS pixels. */
  fontSize: number;
  /** A label with one em between its rounded ends. */
  pill: Stamp;
  digits: Stamp[];
}

interface StyleStamps {
  line: Stamp;
  join: Stamp;
  mark: Stamp;
  labels: LabelStamps[];
}

/** Half the height of a line's stamp, with its glow, in CSS pixels. */
const REACH = (LINE_WIDTH + Math.max(...GLOW_SPREADS)) / 2 + 1;
const LINE_LENGTH = 8;
/** Font sizes to draw labels at, as shrinking them a lot makes them rough. */
const FONT_SIZES = [10, 14, 20, 28];
/** The space around a pill for its border, and a digit's width, in ems. */
const PILL_MARGIN = 0.1;
const DIGIT_WIDTH = 0.8;

const SHEET_WIDTH = 2048;
const GAP = 2;

export type Stamps = ReturnType<typeof createStamps>;

/** Draws the stamps for some styles, at `scale` pixels per CSS pixel. */
function createStamps(styles: StampStyle[], scale: number) {
  const sheet = document.createElement('canvas');
  const drawings: (() => void)[] = [];
  const ctx = sheet.getContext('2d')!;
  let x = GAP;
  let y = GAP;
  let rowHeight = 0;

  /** Finds room for a stamp, sized in CSS pixels, to draw about its middle. */
  function add(width: number, height: number, draw: () => void): Stamp {
    const stamp = {
      x: 0,
      y: 0,
      width: Math.ceil(width * scale),
      height: Math.ceil(height * scale),
    };
    if (x + stamp.width + GAP > SHEET_WIDTH) {
      x = GAP;
      y += rowHeight + GAP;
      rowHeight = 0;
    }
    Object.assign(stamp, { x, y });
    x += stamp.width + GAP;
    rowHeight = Math.max(rowHeight, stamp.height);
    drawings.push(() => {
      ctx.save();
      ctx.translate(stamp.x + stamp.width / 2, stamp.y + stamp.height / 2);
      ctx.scale(stamp.width / width, stamp.height / height);
      draw();
      ctx.restore();
    });
    return stamp;
  }

  function disc(radius: number) {
    ctx.beginPath();
    ctx.arc(0, 0, radius, 0, 2 * Math.PI);
    ctx.fill();
  }

  const all = new Map<StampStyle, StyleStamps>();
  for (const style of styles) {
    const line = add(LINE_LENGTH, 2 * REACH, () => {
      ctx.fillStyle = style.glow;
      for (const spread of GLOW_SPREADS) {
        const width = LINE_WIDTH + spread;
        ctx.fillRect(-LINE_LENGTH / 2, -width / 2, LINE_LENGTH, width);
      }
      ctx.fillStyle = style.color;
      ctx.fillRect(-LINE_LENGTH / 2, -LINE_WIDTH / 2, LINE_LENGTH, LINE_WIDTH);
    });
    // Fills in the outside of a corner. It overlaps the lines that meet there,
    // so its glow is fainter.
    const join = add(2 * REACH, 2 * REACH, () => {
      ctx.fillStyle = style.glow;
      ctx.globalAlpha = 0.5;
      for (const spread of GLOW_SPREADS) disc((LINE_WIDTH + spread) / 2);
      ctx.globalAlpha = 1;
      ctx.fillStyle = style.color;
      disc(LINE_WIDTH / 2);
    });
    const mark = add(2 * MARK_RADIUS + 2, 2 * MARK_RADIUS + 2, () => {
      ctx.fillStyle = style.corner;
      disc(MARK_RADIUS);
    });
    const labels = FONT_SIZES.map((fontSize) => {
      const height = LABEL_HEIGHT * fontSize;
      const width = height + fontSize;
      const margin = 2 * PILL_MARGIN * fontSize;
      const pill = add(width + margin, height + margin, () => {
        ctx.beginPath();
        ctx.roundRect(-width / 2, -height / 2, width, height, height / 2);
        ctx.fillStyle = LABEL_FILL;
        ctx.fill();
        ctx.strokeStyle = style.color;
        ctx.lineWidth = Math.min(1.5, fontSize * 0.1);
        ctx.stroke();
      });
      const digits = Array.from({ length: 10 }, (_, digit) =>
        add(DIGIT_WIDTH * fontSize, height, () => {
          ctx.font = labelFont(fontSize);
          ctx.textAlign = 'center';
          ctx.textBaseline = 'middle';
          ctx.fillStyle = style.color;
          ctx.fillText(String(digit), 0, fontSize * 0.05);
        })
      );
      return { fontSize, pill, digits };
    });
    all.set(style, { line, join, mark, labels });
  }
  sheet.width = SHEET_WIDTH;
  sheet.height = y + rowHeight + GAP;
  for (const draw of drawings) draw();

  /** Stamps a whole stamp, centred on a point. */
  function centred(
    out: CanvasRenderingContext2D,
    stamp: Stamp,
    { x, y }: Point,
    size: number
  ) {
    const width = (stamp.width / scale) * size;
    const height = (stamp.height / scale) * size;
    out.drawImage(
      sheet,
      stamp.x,
      stamp.y,
      stamp.width,
      stamp.height,
      x - width / 2,
      y - height / 2,
      width,
      height
    );
  }

  return {
    /** Draws a closed outline. `cssPixel` is the size of a CSS pixel. */
    outline(
      out: CanvasRenderingContext2D,
      corners: Point[],
      style: StampStyle,
      cssPixel: number
    ) {
      const { line, join, mark } = all.get(style)!;
      const base = out.getTransform();
      const reach = (line.height / scale / 2) * cssPixel;
      corners.forEach((a, i) => {
        const b = corners[(i + 1) % corners.length];
        const length = Math.hypot(b.x - a.x, b.y - a.y);
        if (!length) return;
        const dx = (b.x - a.x) / length;
        const dy = (b.y - a.y) / length;
        out.transform(dx, dy, -dy, dx, a.x, a.y);
        // Only the middle, so that its ends don't fade.
        out.drawImage(
          sheet,
          line.x + line.width / 4,
          line.y,
          line.width / 2,
          line.height,
          0,
          -reach,
          length,
          2 * reach
        );
        out.setTransform(base);
      });
      for (const corner of corners) centred(out, join, corner, cssPixel);
      centred(out, mark, corners[0], cssPixel);
    },

    /** Draws a number in a rounded box. */
    label(
      out: CanvasRenderingContext2D,
      text: string,
      { x, y }: Point,
      {
        width,
        height,
        fontSize,
      }: Record<'width' | 'height' | 'fontSize', number>,
      style: StampStyle,
      cssPixel: number
    ) {
      const { labels } = all.get(style)!;
      const stamps =
        labels.find((l) => l.fontSize * cssPixel >= fontSize) ?? labels.at(-1)!;
      const { pill, digits } = stamps;
      const size = fontSize / stamps.fontSize;

      // The pill's rounded ends, and its middle stretched between them.
      const margin = PILL_MARGIN * fontSize;
      const end = margin + height / 2;
      const endPixels = (end / size) * scale;
      const top = y - height / 2 - margin;
      const slice = (from: number, pixels: number, left: number, w: number) =>
        out.drawImage(
          sheet,
          pill.x + from,
          pill.y,
          pixels,
          pill.height,
          left,
          top,
          w,
          height + 2 * margin
        );
      const left = x - width / 2 - margin;
      const middle = Math.max(width - height, 0);
      slice(0, endPixels, left, end);
      slice(endPixels, pill.width - 2 * endPixels, left + end, middle);
      slice(pill.width - endPixels, endPixels, left + end + middle, end);

      const advance = (width - LABEL_PADDING * fontSize) / text.length;
      for (let i = 0; i < text.length; i++) {
        const at = x + (i - (text.length - 1) / 2) * advance;
        centred(out, digits[Number(text[i])], { x: at, y }, size);
      }
    },
  };
}

const cache = new Map<number, Stamps>();

/**
 * Stamps for drawing at `scale` pixels per CSS pixel. They're always asked for
 * with the same styles.
 */
export function stampsFor(styles: StampStyle[], scale: number): Stamps {
  const rounded = Math.min(Math.max(Math.ceil(scale), 1), 4);
  let stamps = cache.get(rounded);
  if (!stamps) cache.set(rounded, (stamps = createStamps(styles, rounded)));
  return stamps;
}
