import { readFile, writeFile } from 'node:fs/promises';
import { join } from 'node:path';
import { expect, test } from '@playwright/test';
import { FIXTURE, showFixture } from './fixture';
import {
  clickClosing,
  dispatch,
  type Launched,
  launch,
  pageOf,
  pressClosing,
  verifyAndClose,
  windowKinds,
} from './harness';

let ctx: Launched;

test.beforeEach(async () => {
  // The default flow: instant preview off.
  ctx = await launch([], { capture: { instantPreview: false, thumbnailDismissSeconds: 0 } });
  // The X clipboard outlives earlier specs.
  await ctx.app.evaluate(({ clipboard }) => clipboard.clear());
  await showFixture(ctx.app);
});

test.afterEach(async () => {
  await verifyAndClose(ctx);
});

async function overlayShown() {
  await expect
    .poll(() =>
      ctx.app.evaluate(() =>
        globalThis.__anyshot?.windows().some((w) => w.kind === 'overlay' && w.visible),
      ),
    )
    .toBe(true);
}

async function dragCard() {
  await expect.poll(() => windowKinds(ctx.app)).not.toContain('overlay');
  await dispatch(ctx.app, 'captureArea');
  const overlay = await pageOf(ctx.app, 'overlay');
  await overlayShown();
  const { card } = FIXTURE;
  await overlay.mouse.move(card.x, card.y);
  await overlay.mouse.down();
  await overlay.mouse.move(card.x + card.width, card.y + card.height, { steps: 5 });
  await overlay.mouse.up();
  return overlay;
}

async function historyWidths(): Promise<number[]> {
  // Written once the capture is delivered; polled until then.
  const text = await readFile(join(ctx.userData, 'history', 'index.json'), 'utf8').catch(
    () => '[]',
  );
  const index = JSON.parse(text);
  return (index as { width: number }[]).map((e) => e.width);
}

async function clipboardWidth(): Promise<number | null> {
  return ctx.app.evaluate(async ({ clipboard, nativeImage }) => {
    for (const item of await clipboard.read()) {
      if (!item.types.includes('image/png')) continue;
      const blob = (await item.getType('image/png')) as Blob;
      return nativeImage.createFromBuffer(Buffer.from(await blob.arrayBuffer())).getSize().width;
    }
    return null;
  });
}

test('selecting an area captures it at once and shows the thumbnail, whose Edit opens the editor', async () => {
  await dragCard();
  // No edit tools on the selection: the overlay closes and the quick action (copy) ran.
  await expect.poll(() => windowKinds(ctx.app)).not.toContain('overlay');
  await expect.poll(clipboardWidth).toBe(FIXTURE.card.width);
  await expect.poll(historyWidths).toEqual([FIXTURE.card.width]);
  const floating = await pageOf(ctx.app, 'floating');
  await expect(floating.getByTestId('floating-card')).toHaveCount(1);

  await floating.getByTestId('floating-card').hover();
  await clickClosing(floating.getByTestId('floating-edit'));
  const editor = await pageOf(ctx.app, 'editor');
  await expect(editor.getByTestId('editor-size')).toHaveText(
    `${FIXTURE.card.width} × ${FIXTURE.card.height}`,
  );
  await expect.poll(() => windowKinds(ctx.app)).not.toContain('floating');
});

test('full-screen capture is immediate too', async () => {
  const display = await ctx.app.evaluate(({ screen }) => screen.getPrimaryDisplay().size);
  await dispatch(ctx.app, 'captureScreen');
  const floating = await pageOf(ctx.app, 'floating');
  await expect(floating.getByTestId('floating-card')).toHaveCount(1);
  await expect.poll(historyWidths).toEqual([display.width]);
  expect(await windowKinds(ctx.app)).not.toContain('overlay');
});

test('a late hover from the desktop cannot change the released area', async () => {
  await dispatch(ctx.app, 'captureArea');
  const overlay = await pageOf(ctx.app, 'overlay');
  await overlayShown();
  const { x, y, width, height } = FIXTURE.card;
  await overlay.mouse.move(x, y);
  await overlay.mouse.down();
  await overlay.mouse.move(x + width, y + height, { steps: 5 });
  // Mutter can deliver the previous X11 pointer position while mapping the overlay.
  await overlay.evaluate(() => {
    window.dispatchEvent(
      new PointerEvent('pointermove', {
        pointerType: 'mouse',
        buttons: 0,
        clientX: 805,
        clientY: 455,
      }),
    );
  });
  await overlay.mouse.up();
  await expect.poll(clipboardWidth).toBe(width);
});

test('a cancelled drag leaves the overlay ready without copying the screen', async () => {
  await dispatch(ctx.app, 'captureArea');
  const overlay = await pageOf(ctx.app, 'overlay');
  await overlayShown();
  await overlay.mouse.move(50, 50);
  await overlay.mouse.down();
  await overlay.evaluate(() => window.dispatchEvent(new PointerEvent('pointercancel')));
  await overlay.mouse.up();
  const { x, y, width, height } = FIXTURE.card;
  await overlay.mouse.move(x, y);
  await overlay.mouse.down();
  await overlay.mouse.move(x + width, y + height, { steps: 3 });
  await overlay.mouse.up();
  await expect.poll(historyWidths).toEqual([width]);
  await expect.poll(clipboardWidth).toBe(width);
});

test('Linux keeps previews in the corner and excludes them from later captures', async () => {
  const desktop = await ctx.app.evaluate(({ app, screen }) => ({
    platform: app.commandLine.getSwitchValue('ozone-platform'),
    work: screen.getPrimaryDisplay().workArea,
    size: screen.getPrimaryDisplay().size,
  }));
  test.skip(
    process.platform !== 'linux' || desktop.platform === 'wayland',
    'Requires X11 window coordinates',
  );
  await dragCard();
  const floating = await pageOf(ctx.app, 'floating');
  const preview = () =>
    ctx.app.evaluate(
      () => globalThis.__anyshot?.windows().find((w) => w.kind === 'floating' && w.visible)?.bounds,
    );
  const inCorner = async () => {
    const bounds = await preview();
    return (
      bounds &&
      bounds.x + bounds.width === desktop.work.x + desktop.work.width &&
      bounds.y + bounds.height === desktop.work.y + desktop.work.height
    );
  };
  await expect.poll(inCorner).toBe(true);
  await expect(floating.getByTestId('floating-card')).toBeVisible();
  await dispatch(ctx.app, 'captureArea');
  await overlayShown();
  await expect.poll(preview).toBeUndefined();
  await pressClosing(await pageOf(ctx.app, 'overlay'), 'Escape');
  await expect.poll(inCorner).toBe(true);
  expect(await clipboardWidth()).toBe(FIXTURE.card.width);

  await dispatch(ctx.app, 'captureScreen');
  await expect(floating.getByTestId('floating-card')).toHaveCount(2);
  await expect.poll(inCorner).toBe(true);
  await expect.poll(clipboardWidth).toBe(desktop.size.width);
  const pixel = await ctx.app.evaluate(async ({ clipboard, nativeImage }) => {
    for (const item of await clipboard.read()) {
      if (!item.types.includes('image/png')) continue;
      const blob = (await item.getType('image/png')) as Blob;
      const image = nativeImage.createFromBuffer(Buffer.from(await blob.arrayBuffer()));
      const { width, height } = image.getSize();
      const bgra = image.crop({ x: width - 100, y: height - 75, width: 1, height: 1 }).toBitmap();
      return [bgra[2], bgra[1], bgra[0]];
    }
    return null;
  });
  expect(pixel).toEqual(FIXTURE.background);
});

test('a failed Linux auto-copy keeps the screenshot in history and the preview', async () => {
  test.skip(process.platform !== 'linux');
  await writeFile(join(ctx.userData, 'wl-copy'), '#!/bin/sh\nexit 1\n', { mode: 0o700 });
  await ctx.app.evaluate(({ clipboard }, dir) => {
    process.env.PATH = `${dir}:${process.env.PATH}`;
    clipboard.write = async () => {
      throw new Error('clipboard unavailable');
    };
  }, ctx.userData);
  await dragCard();
  await expect.poll(historyWidths).toEqual([FIXTURE.card.width]);
  await expect((await pageOf(ctx.app, 'floating')).getByTestId('floating-card')).toBeVisible();
  expect(ctx.mainLog.some((line) => line.includes('Could not copy the screenshot'))).toBe(true);
});

test('with instant preview on, the selection keeps the edit tools', async () => {
  await ctx.app.evaluate(async () => {
    await globalThis.__anyshot?.patch({ capture: { instantPreview: true } });
  });
  const overlay = await dragCard();
  await expect(overlay.getByTestId('actions')).toBeVisible();
  expect(await windowKinds(ctx.app)).not.toContain('floating');
  expect(await clipboardWidth()).toBeNull();
});
