import type { Page } from '@playwright/test';
import { test, expect, patchDetector } from './support/test';
import type { Scene } from './support/scene';

const TAG = { family: 'tag36h11', id: 3, size: 160 } as const;
const WIDTH = 1280;
const HEIGHT = 720;

/** The camera's view of a tag, `offset` pixels from the middle. */
function tagAt(offset: number): Scene {
  const x = (WIDTH - TAG.size) / 2 + offset;
  const y = (HEIGHT - TAG.size) / 2;
  return { width: WIDTH, height: HEIGHT, tags: [{ ...TAG, x, y }] };
}

/** Sways the camera from side to side until the page closes. */
async function swayCamera(page: Page): Promise<void> {
  await page.evaluate((scenes) => {
    let i = 0;
    setInterval(() => {
      // Forwards through the scenes, then back.
      const step = i++ % (2 * scenes.length - 2);
      window.__e2e.camera.show(
        scenes[Math.min(step, 2 * scenes.length - 2 - step)]
      );
    }, 60);
  }, [-90, -60, -30, 0, 30, 60, 90].map(tagAt));
}

/**
 * How far the tag's outline is from the tag on screen, in CSS pixels, or null
 * if they aren't both there.
 */
async function outlineOffset(page: Page): Promise<number | null> {
  const box = (await page.getByTestId('picture').boundingBox())!;
  // A strip through the tag, above its label and clear of the controls.
  const scale = Math.max(box.width / WIDTH, box.height / HEIGHT);
  const clip = {
    x: box.x,
    y: Math.round(box.y + box.height / 2 - 0.36 * TAG.size * scale),
    width: Math.min(box.width, box.width / 2 + 180 * scale),
    height: 2,
  };
  const png = await page.screenshot({ clip, scale: 'css' });
  return page.evaluate(
    async (url) => {
      const bitmap = await createImageBitmap(await (await fetch(url)).blob());
      const canvas = new OffscreenCanvas(bitmap.width, bitmap.height);
      const ctx = canvas.getContext('2d')!;
      ctx.drawImage(bitmap, 0, 0);
      const { data } = ctx.getImageData(0, 0, bitmap.width, 1);
      let tag: number | null = null;
      let outline: number | null = null;
      for (let x = 0; x < bitmap.width; x++) {
        const [r, g, b] = data.subarray(4 * x);
        if (r < 110 && g > 180 && b > 180) outline ??= x;
        else if (r < 60 && g < 80 && b < 80) tag ??= x;
      }
      return tag === null || outline === null ? null : Math.abs(tag - outline);
    },
    `data:image/png;base64,${png.toString('base64')}`
  );
}

test('outlines stay on tags while the camera moves', async ({
  app,
  page,
  camera,
}) => {
  await app.open();
  await camera.show(tagAt(0));
  await app.expectDetectedTags([TAG.id]);
  await swayCamera(page);

  const offsets: (number | null)[] = [];
  for (let i = 0; i < 20; i++) offsets.push(await outlineOffset(page));
  expect(offsets.filter((o) => o !== null).length).toBeGreaterThan(10);
  expect(Math.max(...offsets.map((o) => o ?? 0))).toBeLessThanOrEqual(4);
});

/** Whether the picture is drawn with the outlines, hiding the live video. */
function videoHidden(page: Page): Promise<boolean> {
  return page.getByTestId('picture').evaluate((canvas: HTMLCanvasElement) => {
    const { width, height } = canvas;
    const ctx = canvas.getContext('2d')!;
    // Clear of the tag in the middle.
    return ctx.getImageData(width / 2, height / 8, 1, 1).data[3] === 255;
  });
}

test('shows the camera live if detection is slow', async ({
  app,
  page,
  camera,
}) => {
  await patchDetector(
    page,
    `const post = self.postMessage.bind(self);
    self.detectorDelay = 300;
    self.postMessage = (message) => {
      const end = performance.now() + self.detectorDelay;
      while (performance.now() < end);
      post(message);
    }`
  );
  await app.open();
  await camera.show(tagAt(0));
  await app.expectDetectedTags([TAG.id]);
  await expect.poll(() => videoHidden(page)).toBe(false);

  // The picture and outlines match again once detection speeds up.
  await page.workers()[0].evaluate('self.detectorDelay = 0');
  await expect.poll(() => videoHidden(page)).toBe(true);
});
