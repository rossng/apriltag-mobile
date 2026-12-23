import { test, tagGrid } from './support/test';

const TIME = /^(?!0\.0)\d+\.\d ms$/;
const RATE = /^[1-9]\d* fps$/;

test('shows how fast tags are found, if asked to', async ({ app, camera }) => {
  await app.open();
  await camera.show(tagGrid([1, 2]));
  await app.expectPerfStats(false);

  await app.setPerfStats(true);
  await app.expectPerfStat('Camera', /^1280×720$/);
  await app.expectPerfStat('Camera rate', RATE);
  await app.expectPerfStat('Detection rate', RATE);
  await app.expectPerfStat('Read frame', /^\d+\.\d ms$/);
  await app.expectPerfStat('Find tags', TIME);
  await app.expectPerfStat('Draw', /^\d+\.\d ms$/);
  await app.expectPerfStat('App delay', TIME);
  await app.expectPerfStat('Outlines', /^In sync$/);
  await app.expectPerfStat('Frames', /^Direct$/);
  await app.expectPerfStat('Detector', /^SIMD$/);

  await app.reload();
  await app.expectPerfStats(true);
  await app.setPerfStats(false);
  await app.expectPerfStats(false);
});

test('shows how long a still picture took', async ({ app }) => {
  await app.open();
  await app.setPerfStats(true);
  await app.viewExample();
  await app.expectPerfStat('Picture', /^\d+×\d+$/);
  await app.expectPerfStat('Find tags', TIME);
});
