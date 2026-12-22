import type { Page } from '@playwright/test';
import { expect, test, tagGrid } from './support/test';

/**
 * Replaces the browser's sharing and copying, which tests can't see, and
 * returns what the app has passed to them. Call before opening the app.
 */
async function recordSharing(
  page: Page,
  { shareSheet }: { shareSheet: 'shares' | 'dismissed' | 'missing' }
) {
  await page.addInitScript((shareSheet) => {
    const log = { shared: [] as string[], copied: [] as string[] };
    Object.assign(window, { sharing: log });
    const share = async ({ url }: ShareData) => {
      if (shareSheet === 'dismissed') throw new DOMException('', 'AbortError');
      log.shared.push(url!);
    };
    Object.defineProperty(navigator, 'share', {
      value: shareSheet === 'missing' ? undefined : share,
    });
    Object.defineProperty(navigator, 'clipboard', {
      value: { writeText: async (text: string) => log.copied.push(text) },
    });
  }, shareSheet);
  return () =>
    page.evaluate(
      () =>
        (
          window as unknown as {
            sharing: { shared: string[]; copied: string[] };
          }
        ).sharing
    );
}

test('a link selects the family and finds the tags', async ({ app }) => {
  await app.openLink('?family=tagStandard52h13&ids=35000,42631');
  await app.expectFamily('tagStandard52h13');
  await app.expectTagsToFind('35000, 42631');
  await app.expectAddressQuery('?family=tagStandard52h13&ids=35000,42631');
});

test('finds the tags in a link among those detected', async ({
  app,
  camera,
}) => {
  await app.openLink('?family=tag36h11&ids=1,3-4');
  await camera.show(tagGrid([1, 2, 3, 4]));
  await app.expectFoundTags([1, 3, 4]);
  await app.expectDetectedTags([1, 2, 3, 4]);
});

test('the address follows the search', async ({ app }) => {
  await app.open();
  await app.expectAddressQuery('');

  await app.findTags('3, 7 - 9');
  await app.expectAddressQuery('?family=tag36h11&ids=3,7-9');
  await app.reload();
  await app.expectTagsToFind('3, 7-9');

  await app.findTags('5');
  await app.expectAddressQuery('?family=tag36h11&ids=5');
  await app.stopFindingTags();
  await app.expectAddressQuery('');
});

test('changing family clears the search from the address', async ({ app }) => {
  await app.openLink('?family=tag36h11&ids=5');
  await app.selectFamily('tag25h9');
  await app.expectTagsToFind(null);
  await app.expectAddressQuery('');
});

test('a link takes priority over the last family and search', async ({
  app,
}) => {
  await app.open();
  await app.selectFamily('tag25h9');
  await app.findTags('8');
  await app.expectAddressQuery('?family=tag25h9&ids=8');

  // IDs alone mean the same to everyone, whatever family they last used.
  await app.openLink('?ids=5');
  await app.expectFamily('tag36h11');
  await app.expectTagsToFind('5');

  await app.openLink('?family=tag16h5');
  await app.expectFamily('tag16h5');
  await app.expectTagsToFind(null);
});

test('flags IDs in a link that are not in the family', async ({ app }) => {
  await app.openLink('?family=tag16h5&ids=1,x,9999');
  await app.expectTagsToFind('1, x, 9999', { invalid: true });
});

for (const family of ['tag99h9', 'constructor']) {
  test(`explains a link to an unknown family, ${family}`, async ({ app }) => {
    await app.openLink(`?family=${family}&ids=5`);
    await app.expectStatus(/doesn’t support/);
    await app.expectFamily('tag36h11');
    await app.expectTagsToFind(null);

    await app.selectFamily('tag25h9');
    await app.expectStatus(null);
  });
}

test('shares a link to the search', async ({ app, page, baseURL }) => {
  const sharing = await recordSharing(page, { shareSheet: 'shares' });
  await app.open();
  await app.findTags('x');
  await app.expectShareable(false);

  await app.findTags('3, 7-9');
  await app.shareLink();
  expect(await sharing()).toEqual({
    shared: [`${baseURL}?family=tag36h11&ids=3,7-9`],
    copied: [],
  });
});

test('copies the link where there is no share sheet', async ({
  app,
  page,
  baseURL,
}) => {
  const sharing = await recordSharing(page, { shareSheet: 'missing' });
  await app.open();
  await app.findTags('5');
  await app.shareLink();
  await app.expectLinkCopied();
  expect((await sharing()).copied).toEqual([
    `${baseURL}?family=tag36h11&ids=5`,
  ]);
});

test('dismissing the share sheet copies nothing', async ({ app, page }) => {
  const sharing = await recordSharing(page, { shareSheet: 'dismissed' });
  await app.open();
  await app.findTags('5');
  await app.shareLink();
  await app.expectShareable(true);
  expect(await sharing()).toEqual({ shared: [], copied: [] });
});

test('shares collected tags as a link that finds them', async ({
  app,
  camera,
  page,
}) => {
  const sharing = await recordSharing(page, { shareSheet: 'shares' });
  await app.open();
  await app.setMode('Collect');
  await app.startCollecting();
  await camera.show(tagGrid([1, 2, 3, 5]));
  await app.expectDetectedTags([1, 2, 3, 5]);
  await app.stopCollecting();
  await app.shareLink();

  const [url] = (await sharing()).shared;
  await app.openLink(new URL(url).search);
  await app.expectTagsToFind('1-3, 5');
  await camera.show(tagGrid([1, 2, 3, 4, 5]));
  await app.expectFoundTags([1, 2, 3, 5]);
});

test('a link works offline once the app has been visited', async ({
  app,
  page,
  context,
}) => {
  await app.open();
  await page.waitForFunction(() => navigator.serviceWorker.controller);
  await context.setOffline(true);
  await app.openLink('?family=tag25h9&ids=3');
  await app.expectFamily('tag25h9');
  await app.expectTagsToFind('3');
});
