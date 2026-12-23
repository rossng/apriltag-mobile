import type { Page } from '@playwright/test';
import { test, expect, patchDetector, tagGrid } from './support/test';

/** Which of the detector's builds the page downloads. */
function trackDetectors(page: Page) {
  const loaded = new Set<string>();
  page.on('request', (request) => {
    const name = /(apriltag_wasm(_fallback)?)-[^/]*\.wasm$/.exec(request.url());
    if (name) loaded.add(name[1]);
  });
  return loaded;
}

test('uses the fast detector where SIMD is supported', async ({
  app,
  page,
  camera,
}) => {
  const loaded = trackDetectors(page);
  await app.open();
  await camera.show(tagGrid([4, 5]));
  await app.expectDetectedTags([4, 5]);
  expect([...loaded]).toEqual(['apriltag_wasm']);
});

test('detects tags in browsers without SIMD', async ({ app, page, camera }) => {
  const loaded = trackDetectors(page);
  await patchDetector(page, 'WebAssembly.validate = () => false');
  await app.open();
  await camera.show(tagGrid([4, 5]));
  await app.expectDetectedTags([4, 5]);
  expect([...loaded]).toEqual(['apriltag_wasm_fallback']);
});
