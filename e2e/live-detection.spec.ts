import { test, tagGrid } from './support/test';

test('detects tags from the camera and freezes them when paused', async ({
  app,
  camera,
}) => {
  await app.open();

  await camera.show(tagGrid([1, 2]));
  await app.expectDetectedTags([1, 2]);

  await app.pause();
  await camera.show(tagGrid([3]));
  await app.expectDetectedTags([1, 2]);

  await app.resume();
  await app.expectDetectedTags([3]);
});

test('detects tags in browsers without direct access to frames', async ({
  app,
  camera,
  page,
}) => {
  await page.addInitScript(() => {
    delete (window as { VideoFrame?: unknown }).VideoFrame;
  });
  await app.open();
  await app.setPerfStats(true);
  await app.expectPerfStat('Frames', /^Via canvas$/);
  await camera.show(tagGrid([1, 2]));
  await app.expectDetectedTags([1, 2]);
});

test('collect mode accumulates tags seen across frames', async ({
  app,
  camera,
}) => {
  await app.open();
  await app.setMode('Collect');

  // Show each scene only once collecting, so the readout can only match
  // after a frame has been collected.
  await app.startCollecting();
  await camera.show(tagGrid([0, 1, 2, 3]));
  await app.expectDetectedTags([0, 1, 2, 3]);

  await camera.show(tagGrid([4, 5, 6, 7]));
  await app.expectDetectedTags([4, 5, 6, 7]);

  await app.stopCollecting();
  await app.expectCollectedTags(['0-7']);
});

test('detects and finds tags among many in one frame', async ({
  app,
  camera,
}) => {
  const ids = Array.from({ length: 144 }, (_, i) => i);
  await app.open();
  await camera.show(tagGrid(ids, { cols: 16 }));
  await app.expectDetectedTags(ids);

  await app.findTags('7, 70, 140-143');
  await app.expectFoundTags([7, 70, 140, 141, 142, 143]);
});

test.describe('with a camera that gives RGB frames', () => {
  test.use({ fakeCamera: { devices: 1, denied: false, rgb: true } });

  test('detects tags', async ({ app, camera }) => {
    await app.open();
    await app.setPerfStats(true);
    await camera.show(tagGrid([1, 2]));
    await app.expectDetectedTags([1, 2]);
    await app.expectPerfStat('Frames', /^Direct$/);
  });
});

test.describe('in browsers that don’t say if frames are rotated', () => {
  test.beforeEach(async ({ page }) => {
    await page.addInitScript(() => {
      delete (VideoFrame.prototype as { rotation?: unknown }).rotation;
    });
  });

  test('uses frames directly once they’re found to be upright', async ({
    app,
    camera,
  }) => {
    await app.open();
    await app.setPerfStats(true);
    // An empty view looks the same either way up.
    await app.expectPerfStat('Detection rate', /^[1-9]\d* fps$/);
    await app.expectPerfStat('Frames', /^Via canvas$/);

    await camera.show(tagGrid([1, 2, 3]));
    await app.expectDetectedTags([1, 2, 3]);
    await app.expectPerfStat('Frames', /^Direct$/);
    await app.expectDetectedTags([1, 2, 3]);
  });

  test('doesn’t use frames that are upside down', async ({
    app,
    camera,
    page,
  }) => {
    await page.addInitScript(() => {
      const copyTo = VideoFrame.prototype.copyTo;
      VideoFrame.prototype.copyTo = async function (buffer, options) {
        const layout = await copyTo.call(this, buffer, options);
        const { width, height } = this.visibleRect!;
        // Some browsers give the fake camera's frames in RGB.
        const bytes =
          this.format!.includes('RGB') || this.format!.includes('BGR') ? 4 : 1;
        (buffer as Uint8Array).subarray(0, width * height * bytes).reverse();
        return layout;
      };
    });
    await app.open();
    await app.setPerfStats(true);
    await camera.show(tagGrid([1, 2, 3]));
    // Longer than it takes to check the frames.
    await app.expectDetectedTags([1, 2, 3], { stableForMs: 2500 });
    await app.expectPerfStat('Frames', /^Via canvas$/);
  });
});
